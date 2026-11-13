#include "session.hpp"

#include "lock_state.hpp"
#include "scale.hpp"

#include <wayland-client.h>

#include "ext-session-lock-v1-client-protocol.h"

#include <xkbcommon/xkbcommon.h>

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

namespace latch {
namespace {

struct Buffer {
    wl_buffer* buffer = nullptr;
    uint8_t* data = nullptr;
    int stride = 0;
    int height = 0;
};

struct Output {
    uint32_t id = 0;
    wl_output* output = nullptr;
    std::string name;
    int scale = 1;
    wl_surface* surface = nullptr;
    ext_session_lock_surface_v1* lock_surface = nullptr;
    Buffer buffer;
    int width = 0;
    int height = 0;
};

struct Client {
    SessionRequest request;
    LockMachine machine;
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    wl_seat* seat = nullptr;
    wl_keyboard* keyboard = nullptr;
    ext_session_lock_manager_v1* manager = nullptr;
    ext_session_lock_v1* lock = nullptr;
    xkb_context* xkb = nullptr;
    xkb_keymap* keymap = nullptr;
    struct xkb_state* key_state = nullptr;
    std::vector<Output> outputs;
    std::string password;
    bool failed = false;
    bool checking = false;
    bool caps_lock = false;
    wl_surface* focus = nullptr;
    bool ready_sent = false;
    bool running = true;
    int code = 0;

    explicit Client(SessionRequest request_in)
        : request(std::move(request_in))
        , machine(request.require_lock)
    {
    }
};

void destroy_buffer(Buffer& buffer)
{
    if (buffer.buffer) {
        wl_buffer_destroy(buffer.buffer);
    }
    if (buffer.data) {
        munmap(buffer.data, static_cast<size_t>(buffer.stride * buffer.height));
    }
    buffer = {};
}

int create_shm_fd(size_t size)
{
    int fd = memfd_create("latch", MFD_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    if (ftruncate(fd, static_cast<off_t>(size)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

bool commit_frame(Client& client, Output& output, int width, int height)
{
    const auto plan = plan_scale(width, height, std::nullopt, output.scale);
    if (!plan) {
        client.machine.commit(output.id, width, height, true);
        return false;
    }
    destroy_buffer(output.buffer);
    const int stride = plan->buffer_width * 4;
    const size_t bytes = static_cast<size_t>(stride) * static_cast<size_t>(plan->buffer_height);
    const int fd = create_shm_fd(bytes);
    if (fd < 0) {
        return false;
    }
    void* mapped = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapped == MAP_FAILED) {
        close(fd);
        return false;
    }
    auto* pixels = static_cast<uint8_t*>(mapped);
    PaintRequest paint;
    paint.output_name = output.name.empty() ? std::to_string(output.id) : output.name;
    paint.width = plan->buffer_width;
    paint.height = plan->buffer_height;
    paint.logical_width = width;
    paint.logical_height = height;
    const bool any_focus = client.focus != nullptr;
    paint.focused = any_focus ? output.surface == client.focus : &output == &client.outputs.front();
    paint.show_field = paint.focused;
    paint.typed = static_cast<int>(client.password.size());
    paint.failed = client.failed;
    paint.checking = client.checking;
    paint.caps_lock = client.caps_lock;
    if (client.request.paint) {
        client.request.paint(paint, pixels, stride);
    } else {
        std::memset(pixels, 0x1a, bytes);
    }
    wl_shm_pool* pool = wl_shm_create_pool(client.shm, fd, static_cast<int32_t>(bytes));
    close(fd);
    output.buffer.buffer = wl_shm_pool_create_buffer(pool, 0, plan->buffer_width, plan->buffer_height, stride,
                                                     WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    output.buffer.data = pixels;
    output.buffer.stride = stride;
    output.buffer.height = plan->buffer_height;
    const uint32_t surface_version = wl_proxy_get_version(reinterpret_cast<wl_proxy*>(output.surface));
    if (surface_version >= 6) {
        wl_surface_set_buffer_scale(output.surface, plan->buffer_scale);
    }
    wl_surface_attach(output.surface, output.buffer.buffer, 0, 0);
    if (surface_version >= 4) {
        wl_surface_damage_buffer(output.surface, 0, 0, plan->buffer_width, plan->buffer_height);
    } else {
        wl_surface_damage(output.surface, 0, 0, width, height);
    }
    wl_surface_commit(output.surface);
    return client.machine.commit(output.id, width, height, false);
}

void repaint(Client& client)
{
    for (auto& output : client.outputs) {
        if (output.surface && output.width > 0 && output.height > 0) {
            commit_frame(client, output, output.width, output.height);
        }
    }
    if (client.display) {
        wl_display_flush(client.display);
    }
}

void maybe_ready(Client& client)
{
    if (client.ready_sent || !client.machine.secure()) {
        return;
    }
    client.ready_sent = true;
    if (client.request.ready_fd >= 0) {
        const char byte = '\n';
        (void)write(client.request.ready_fd, &byte, 1);
    }
    if (client.request.on_ready) {
        client.request.on_ready();
    }
}

void finish(Client& client, int code)
{
    client.code = code;
    client.running = false;
}

Output* output_from_wl(Client& client, wl_output* output)
{
    for (auto& slot : client.outputs) {
        if (slot.output == output) {
            return &slot;
        }
    }
    return nullptr;
}

void configure_surface(void* data, ext_session_lock_surface_v1* surface, uint32_t serial, uint32_t width,
                       uint32_t height)
{
    auto* client = static_cast<Client*>(data);
    for (auto& output : client->outputs) {
        if (output.lock_surface != surface) {
            continue;
        }
        output.width = static_cast<int>(width);
        output.height = static_cast<int>(height);
        client->machine.configure(output.id, serial, static_cast<int>(width), static_cast<int>(height));
        if (!client->machine.ack(output.id, serial)) {
            finish(*client, 2);
            return;
        }
        ext_session_lock_surface_v1_ack_configure(surface, serial);
        if (!commit_frame(*client, output, static_cast<int>(width), static_cast<int>(height))) {
            finish(*client, client->machine.exit_code().value_or(2));
            return;
        }
        maybe_ready(*client);
        return;
    }
}

const ext_session_lock_surface_v1_listener kSurfaceListener{configure_surface};

void make_lock_surface(Client& client, Output& output)
{
    if (!client.lock || output.surface) {
        return;
    }
    client.machine.output_appeared(output.id);
    if (!client.machine.note_surface(output.id)) {
        finish(client, 2);
        return;
    }
    output.surface = wl_compositor_create_surface(client.compositor);
    output.lock_surface = ext_session_lock_v1_get_lock_surface(client.lock, output.surface, output.output);
    ext_session_lock_surface_v1_add_listener(output.lock_surface, &kSurfaceListener, &client);
    ext_session_lock_surface_v1_set_user_data(output.lock_surface, &client);
}

void on_locked(void* data, ext_session_lock_v1*)
{
    auto* client = static_cast<Client*>(data);
    client->machine.lock_granted(true);
    maybe_ready(*client);
}

void on_finished(void* data, ext_session_lock_v1* lock)
{
    auto* client = static_cast<Client*>(data);
    client->machine.finished();
    if (client->machine.saw_locked()) {
        if (client->machine.request_unlock()) {
            ext_session_lock_v1_unlock_and_destroy(lock);
            client->lock = nullptr;
        }
        return;
    }
    if (client->machine.request_destroy()) {
        ext_session_lock_v1_destroy(lock);
        client->lock = nullptr;
    }
    finish(*client, client->machine.exit_code().value_or(0));
}

const ext_session_lock_v1_listener kLockListener{on_locked, on_finished};

void submit_password(Client& client)
{
    client.checking = true;
    client.failed = false;
    repaint(client);
    const bool ok = client.request.authenticate && client.request.authenticate(client.password);
    client.checking = false;
    client.password.clear();
    if (!ok) {
        client.failed = true;
        repaint(client);
        return;
    }
    if (!client.machine.request_unlock() || !client.lock) {
        return;
    }
    if (client.request.on_unlock) {
        client.request.on_unlock();
    }
    ext_session_lock_v1_unlock_and_destroy(client.lock);
    client.lock = nullptr;
    wl_display_roundtrip(client.display);
    finish(client, 0);
}

void on_keymap(void* data, wl_keyboard*, uint32_t format, int32_t fd, uint32_t size)
{
    auto* client = static_cast<Client*>(data);
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
        close(fd);
        return;
    }
    void* mapped = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (mapped == MAP_FAILED) {
        return;
    }
    client->keymap = xkb_keymap_new_from_string(client->xkb, static_cast<const char*>(mapped),
                                                XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(mapped, size);
    if (client->keymap) {
        client->key_state = xkb_state_new(client->keymap);
    }
}

void on_enter(void* data, wl_keyboard*, uint32_t, wl_surface* surface, wl_array*)
{
    auto* client = static_cast<Client*>(data);
    client->focus = surface;
    repaint(*client);
}
void on_leave(void*, wl_keyboard*, uint32_t, wl_surface*) {}

void on_key(void* data, wl_keyboard*, uint32_t, uint32_t, uint32_t key, uint32_t state)
{
    auto* client = static_cast<Client*>(data);
    if (state != WL_KEYBOARD_KEY_STATE_PRESSED || !client->key_state) {
        return;
    }
    const xkb_keysym_t sym = xkb_state_key_get_one_sym(client->key_state, key + 8);
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
        submit_password(*client);
        return;
    }
    client->failed = false;
    if (sym == XKB_KEY_BackSpace) {
        if (!client->password.empty()) {
            client->password.pop_back();
        }
        repaint(*client);
        return;
    }
    char utf8[8] = {};
    const int n = xkb_state_key_get_utf8(client->key_state, key + 8, utf8, sizeof utf8);
    if (n > 0) {
        client->password.append(utf8, static_cast<size_t>(n));
    }
    repaint(*client);
}

void on_modifiers(void* data, wl_keyboard*, uint32_t, uint32_t depressed, uint32_t latched, uint32_t locked,
                  uint32_t group)
{
    auto* client = static_cast<Client*>(data);
    if (client->key_state) {
        xkb_state_update_mask(client->key_state, depressed, latched, locked, 0, 0, group);
        client->caps_lock = xkb_state_led_name_is_active(client->key_state, XKB_LED_NAME_CAPS) == 1;
    }
    repaint(*client);
}
void on_repeat(void*, wl_keyboard*, int32_t, int32_t) {}

const wl_keyboard_listener kKeyboardListener{on_keymap, on_enter, on_leave, on_key, on_modifiers, on_repeat};

void seat_caps(void* data, wl_seat* seat, uint32_t capabilities)
{
    auto* client = static_cast<Client*>(data);
    if ((capabilities & WL_SEAT_CAPABILITY_KEYBOARD) && !client->keyboard) {
        client->keyboard = wl_seat_get_keyboard(seat);
        wl_keyboard_add_listener(client->keyboard, &kKeyboardListener, client);
    }
}
void seat_name(void*, wl_seat*, const char*) {}
const wl_seat_listener kSeatListener{seat_caps, seat_name};

void output_geometry(void*, wl_output*, int32_t, int32_t, int32_t, int32_t, int32_t, const char*, const char*,
                     int32_t)
{
}
void output_mode(void*, wl_output*, uint32_t, int32_t, int32_t, int32_t) {}
void output_done(void*, wl_output*) {}
void output_scale(void* data, wl_output* output, int32_t factor)
{
    auto* client = static_cast<Client*>(data);
    if (auto* slot = output_from_wl(*client, output)) {
        slot->scale = std::max(factor, 1);
    }
}
void output_name(void* data, wl_output* output, const char* name)
{
    auto* client = static_cast<Client*>(data);
    if (auto* slot = output_from_wl(*client, output)) {
        slot->name = name;
    }
}
void output_description(void*, wl_output*, const char*) {}
const wl_output_listener kOutputListener{output_geometry, output_mode, output_done, output_scale, output_name,
                                         output_description};

void on_global(void* data, wl_registry* registry, uint32_t name, const char* interface, uint32_t version)
{
    auto* client = static_cast<Client*>(data);
    if (std::strcmp(interface, wl_compositor_interface.name) == 0) {
        client->compositor = static_cast<wl_compositor*>(
            wl_registry_bind(registry, name, &wl_compositor_interface, std::min(version, 6u)));
    } else if (std::strcmp(interface, wl_shm_interface.name) == 0) {
        client->shm = static_cast<wl_shm*>(wl_registry_bind(registry, name, &wl_shm_interface, 1));
    } else if (std::strcmp(interface, wl_seat_interface.name) == 0) {
        client->seat = static_cast<wl_seat*>(
            wl_registry_bind(registry, name, &wl_seat_interface, std::min(version, 5u)));
        wl_seat_add_listener(client->seat, &kSeatListener, client);
    } else if (std::strcmp(interface, wl_output_interface.name) == 0) {
        Output output;
        output.id = name;
        output.output = static_cast<wl_output*>(
            wl_registry_bind(registry, name, &wl_output_interface, std::min(version, 4u)));
        client->outputs.push_back(output);
        wl_output_add_listener(client->outputs.back().output, &kOutputListener, client);
    } else if (std::strcmp(interface, ext_session_lock_manager_v1_interface.name) == 0) {
        client->manager = static_cast<ext_session_lock_manager_v1*>(
            wl_registry_bind(registry, name, &ext_session_lock_manager_v1_interface, 1));
    }
}

void on_global_remove(void*, wl_registry*, uint32_t) {}

const wl_registry_listener kRegistryListener{on_global, on_global_remove};

} // namespace

int run_session(const SessionRequest& request)
{
    Client client(request);
    client.xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    client.display = wl_display_connect(nullptr);
    if (!client.display) {
        return 5;
    }
    client.registry = wl_display_get_registry(client.display);
    wl_registry_add_listener(client.registry, &kRegistryListener, &client);
    wl_display_roundtrip(client.display);
    wl_display_roundtrip(client.display);
    if (!client.manager || !client.compositor || !client.shm) {
        client.machine.missing_global();
        wl_display_disconnect(client.display);
        return 3;
    }
    client.lock = ext_session_lock_manager_v1_lock(client.manager);
    ext_session_lock_v1_add_listener(client.lock, &kLockListener, &client);
    for (auto& output : client.outputs) {
        make_lock_surface(client, output);
    }
    while (client.running && wl_display_dispatch(client.display) != -1) {
    }
    if (client.running && wl_display_get_error(client.display) != 0) {
        if (client.machine.unlock_was_sent()) {
            client.machine.unlock_already_gone();
            client.code = 0;
            client.running = false;
        } else {
            client.code = 2;
            client.running = false;
        }
    }
    if (client.key_state) {
        xkb_state_unref(client.key_state);
    }
    if (client.keymap) {
        xkb_keymap_unref(client.keymap);
    }
    if (client.xkb) {
        xkb_context_unref(client.xkb);
    }
    wl_display_disconnect(client.display);
    if (!client.running) {
        return client.code;
    }
    return client.machine.exit_code().value_or(client.code);
}

} // namespace latch
