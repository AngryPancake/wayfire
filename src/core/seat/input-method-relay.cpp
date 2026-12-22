#include <wayfire/util/log.hpp>
#include "input-method-relay.hpp"
#include <wayfire/core.hpp>
#include "core/seat/seat-impl.hpp"

#include <wayfire/unstable/wlr-text-input-v3-popup.hpp>

#include <algorithm>
#include <wayland-server-core.h>

static void reset_text_input_enable(wlr_text_input_v3 *input)
{
    input->pending_enabled = false;
    input->current_enabled = false;
    input->active_features = 0;
}

static void enter_text_input(wlr_text_input_v3 *input, wlr_surface *surface)
{
    if (!surface || (wl_resource_get_client(input->resource) != wl_resource_get_client(surface->resource)))
    {
        return;
    }

    // wlroots keeps the old enabled state across leave, but the client must enable again.
    reset_text_input_enable(input);
    wlr_text_input_v3_send_enter(input, surface);
}

wf::input_method_relay::input_method_relay()
{
    on_text_input_new.set_callback([&] (void *data)
    {
        auto input = static_cast<wlr_text_input_v3*>(data);
        text_inputs.push_back(std::make_unique<wf::text_input>(this, input));
        if (auto view = wf::node_to_view(wf::get_core().seat->get_active_node()))
        {
            enter_text_input(input, view->get_keyboard_focus_surface());
        }
    });

    on_input_method_new.set_callback([&] (void *data)
    {
        auto new_input_method = static_cast<wlr_input_method_v2*>(data);
        if (input_method != nullptr)
        {
            LOGC(IM, "Attempted to connect second input method");
            wlr_input_method_v2_send_unavailable(new_input_method);

            return;
        }

        LOGC(IM, "new input method connected");
        input_method = new_input_method;
        last_done_serial.reset();
        next_done_serial = 0;
        on_input_method_commit.connect(&input_method->events.commit);
        on_input_method_destroy.connect(&input_method->events.destroy);
        on_grab_keyboard.connect(&input_method->events.grab_keyboard);
        on_new_popup_surface.connect(&input_method->events.new_popup_surface);

        activate_im();
    });

    on_input_method_commit.set_callback([&] (void *data)
    {
        // When we switch focus, we send a done event to the IM.
        // The IM may need time to process further events and may send additional commits after switching
        // focus, which belong to the old text input.
        //
        // To prevent this, we simply ignore commits which do not acknowledge the newest done event from the
        // compositor.
        if (input_method->current_serial < last_done_serial.value_or(0))
        {
            LOGC(IM, "focus just changed, ignore input method commit");
            return;
        }

        auto *text_input = find_focused_text_input_v3();
        if (text_input == nullptr)
        {
            return;
        }

        if (input_method->current.preedit.text)
        {
            wlr_text_input_v3_send_preedit_string(text_input,
                input_method->current.preedit.text,
                input_method->current.preedit.cursor_begin,
                input_method->current.preedit.cursor_end);
        }

        if (input_method->current.commit_text)
        {
            wlr_text_input_v3_send_commit_string(text_input,
                input_method->current.commit_text);
        }

        if (input_method->current.delete_.before_length ||
            input_method->current.delete_.after_length)
        {
            wlr_text_input_v3_send_delete_surrounding_text(text_input,
                input_method->current.delete_.before_length,
                input_method->current.delete_.after_length);
        }

        wlr_text_input_v3_send_done(text_input);
    });

    on_input_method_destroy.set_callback([&] (void *data)
    {
        on_input_method_commit.disconnect();
        on_input_method_destroy.disconnect();
        on_grab_keyboard.disconnect();
        on_grab_keyboard_destroy.disconnect();
        on_new_popup_surface.disconnect();
        input_method  = nullptr;
        keyboard_grab = nullptr;
        if (auto input = find_focused_text_input_v3())
        {
            // The IM may have disconnected with a client commit still pending.
            wlr_text_input_v3_send_done(input);
        }
    });

    on_grab_keyboard.set_callback([&] (void *data)
    {
        if (keyboard_grab != nullptr)
        {
            LOGW("Attempted to grab input method keyboard twice");
            return;
        }

        keyboard_grab = static_cast<wlr_input_method_keyboard_grab_v2*>(data);
        on_grab_keyboard_destroy.connect(&keyboard_grab->events.destroy);
    });

    on_grab_keyboard_destroy.set_callback([&] (void *data)
    {
        on_grab_keyboard_destroy.disconnect();
        keyboard_grab = nullptr;
    });

    on_new_popup_surface.set_callback([&] (void *data)
    {
        auto popup = static_cast<wlr_input_popup_surface_v2*>(data);
        popup_surfaces.push_back(wf::text_input_v3_popup::create(this, popup->surface));
        popup_surfaces.back()->on_destroy.set_callback([this, view = popup_surfaces.back().get()] (void*)
        {
            auto it = std::remove_if(popup_surfaces.begin(), popup_surfaces.end(),
                [&] (const auto & suf) { return suf.get() == view; });
            popup_surfaces.erase(it, popup_surfaces.end());
        });
        popup_surfaces.back()->on_destroy.connect(&popup->events.destroy);
    });

    auto& core = wf::get_core();
    if (core.protocols.text_input && core.protocols.input_method)
    {
        on_text_input_new.connect(&core.protocols.text_input->events.new_text_input);
        on_input_method_new.connect(&core.protocols.input_method->events.new_input_method);
        core.connect(&keyboard_focus_changed);
    }
}

void wf::input_method_relay::send_im_state(wlr_text_input_v3 *input)
{
    if (!input_method)
    {
        // Chromium waits for a matching done serial before sending further cursor updates.
        wlr_text_input_v3_send_done(input);
        return;
    }

    wlr_input_method_v2_send_surrounding_text(
        input_method,
        input->current.surrounding.text,
        input->current.surrounding.cursor,
        input->current.surrounding.anchor);
    wlr_input_method_v2_send_text_change_cause(
        input_method,
        input->current.text_change_cause);
    wlr_input_method_v2_send_content_type(input_method,
        input->current.content_type.hint,
        input->current.content_type.purpose);
    send_im_done();
}

void wf::input_method_relay::send_im_done()
{
    last_done_serial = next_done_serial;
    next_done_serial++;
    wlr_input_method_v2_send_done(input_method);
}

void wf::input_method_relay::activate_im()
{
    if (auto input = find_focused_text_input_v3())
    {
        if (input_method)
        {
            wlr_input_method_v2_send_activate(input_method);
        }

        send_im_state(input);
    }
}

void wf::input_method_relay::enable_text_input(wlr_text_input_v3 *input)
{
    if (!input->focused_surface || (active_text_input && (active_text_input != input)))
    {
        // wlroots has already applied the request before emitting enable.
        reset_text_input_enable(input);
        return;
    }

    active_text_input = input;
    activate_im();
}

void wf::input_method_relay::disable_text_input(wlr_text_input_v3 *input)
{
    if (active_text_input != input)
    {
        return;
    }

    active_text_input = nullptr;
    if (input_method)
    {
        wlr_input_method_v2_send_deactivate(input_method);
        send_im_done();
    }
}

void wf::input_method_relay::remove_text_input(wlr_text_input_v3 *input)
{
    auto it = std::remove_if(text_inputs.begin(),
        text_inputs.end(),
        [&] (const auto & inp)
    {
        return inp->input == input;
    });
    text_inputs.erase(it, text_inputs.end());
}

bool wf::input_method_relay::should_grab(wlr_keyboard *kbd)
{
    if ((keyboard_grab == nullptr) || !find_focused_text_input_v3())
    {
        return false;
    }

    return !is_im_sent(kbd);
}

bool wf::input_method_relay::is_im_sent(wlr_keyboard *kbd)
{
    struct wlr_virtual_keyboard_v1 *virtual_keyboard = wlr_input_device_get_virtual_keyboard(&kbd->base);
    if (!virtual_keyboard)
    {
        return false;
    }

    // We have already identified the device as IM-based device
    auto device_impl = (wf::input_device_impl_t*)kbd->base.data;
    if (device_impl->is_im_keyboard)
    {
        return true;
    }

    if (this->input_method)
    {
        // This is a workaround because we do not have sufficient information to know which virtual keyboards
        // are connected to IMs
        auto im_client   = wl_resource_get_client(input_method->resource);
        auto vkbd_client = wl_resource_get_client(virtual_keyboard->resource);

        if (im_client == vkbd_client)
        {
            device_impl->is_im_keyboard = true;
            return true;
        }
    }

    return false;
}

bool wf::input_method_relay::handle_key(struct wlr_keyboard *kbd, uint32_t time, uint32_t key,
    uint32_t state)
{
    if (!should_grab(kbd))
    {
        return false;
    }

    wlr_input_method_keyboard_grab_v2_set_keyboard(keyboard_grab, kbd);
    wlr_input_method_keyboard_grab_v2_send_key(keyboard_grab, time, key, state);
    return true;
}

bool wf::input_method_relay::handle_modifier(struct wlr_keyboard *kbd)
{
    if (!should_grab(kbd))
    {
        return false;
    }

    wlr_input_method_keyboard_grab_v2_set_keyboard(keyboard_grab, kbd);
    wlr_input_method_keyboard_grab_v2_send_modifiers(keyboard_grab, &kbd->modifiers);
    return true;
}

wlr_text_input_v3*wf::input_method_relay::find_focused_text_input_v3()
{
    return active_text_input && active_text_input->focused_surface ? active_text_input : nullptr;
}

void wf::input_method_relay::set_focus(wlr_surface *surface)
{
    if (active_text_input && (!surface || (active_text_input->focused_surface != surface)))
    {
        disable_text_input(active_text_input);
    }

    // Finish leaving the old surface on every object before entering the new one.
    for (auto& text_input : text_inputs)
    {
        auto focused = text_input->input->focused_surface;
        if (focused && (focused != surface))
        {
            wlr_text_input_v3_send_leave(text_input->input);
        }
    }

    for (auto& text_input : text_inputs)
    {
        if (!text_input->input->focused_surface)
        {
            enter_text_input(text_input->input, surface);
        }
    }
}

wf::input_method_relay::~input_method_relay()
{}

wf::text_input::text_input(wf::input_method_relay *rel, wlr_text_input_v3 *in) :
    relay(rel), input(in)
{
    on_text_input_enable.set_callback([&] (void *data)
    {
        relay->enable_text_input(input);
    });

    on_text_input_commit.set_callback([&] (void *data)
    {
        if (relay->find_focused_text_input_v3() != input)
        {
            return;
        }

        relay->send_im_state(input);

        wf::text_input_commit_signal sigdata;
        sigdata.cursor_rect = input->current.cursor_rectangle;
        relay->emit(&sigdata);
    });

    on_text_input_disable.set_callback([&] (void *data)
    {
        relay->disable_text_input(input);
    });

    on_text_input_destroy.set_callback([&] (void *data)
    {
        relay->disable_text_input(input);

        on_text_input_enable.disconnect();
        on_text_input_commit.disconnect();
        on_text_input_disable.disconnect();
        on_text_input_destroy.disconnect();

        // NOTE: the call destroys `this`
        relay->remove_text_input(input);
    });

    on_text_input_enable.connect(&input->events.enable);
    on_text_input_commit.connect(&input->events.commit);
    on_text_input_disable.connect(&input->events.disable);
    on_text_input_destroy.connect(&input->events.destroy);
}

wf::text_input::~text_input()
{}
