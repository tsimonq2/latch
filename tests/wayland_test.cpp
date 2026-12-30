#include "check.hpp"
#include "session.hpp"

#include <wayland-server-core.h>
#include <wayland-server-protocol.h>
#include <wayland-server.h>

#include "ext-session-lock-v1-server-protocol.h"

#include <xkbcommon/xkbcommon.h>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/select.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

namespace {

struct MockSurface {
    struct Mock* mock = nullptr;
    wl_resource* wl_surf = nullptr;
    wl_resource* lock_surf = nullptr;
    int configured_w = 0;
    int configured_h = 0;
    uint32_t configured_serial = 0;
    uint32_t acked_serial = 0;
    bool acked = false;
    int attached_w = 0;
    int attached_h = 0;
    int buffer_scale = 1;
    wl_resource* pending_buffer = nullptr;
};

struct MockBuffer {
    int width = 0;
    int height = 0;
};

struct Mock {
    wl_display* display = nullptr;
    bool lock_immediately = false;
    bool type_password = true;
    bool type_wrong_first = false;
    bool type_ctrl_u_caps = false;
    bool test_repeat = false;
    bool hotplug_on_commit = false;
    bool disconnect_after_lock = false;
    bool reject = false;
    int output_count = 1;
    std::atomic<int> commits{0};
    std::atomic<int> protocol_violations{0};
    std::atomic<bool> locked_sent{false};
    std::atomic<bool> locked_before_any_commit{false};
    std::atomic<bool> unlocked{false};
    std::atomic<bool> running{true};
    wl_resource* lock_resource = nullptr;
    wl_resource* keyboard = nullptr;
    wl_client* disconnect_client = nullptr;
    wl_global* extra_output_global = nullptr;
    bool hotplug_added = false;
    bool hotplug_removed = false;
    bool action_triggered = false;
    std::string keymap;
    std::string socket_name;
    int surfaces = 0;
    std::thread thread;
    struct Tagged {
        Mock* mock = nullptr;
        const wl_interface* interface = nullptr;
        const void* implementation = nullptr;
        const char* output_name = nullptr;
        int width = 0;
        int height = 0;
    };
    std::vector<Tagged> tags;
    std::vector<MockSurface*> mock_surfaces;
    uint32_t next_serial = 1;

    void start(const std::filesystem::path& runtime)
    {
        setenv("XDG_RUNTIME_DIR", runtime.c_str(), 1);
        display = wl_display_create();
        socket_name = "wayland-latch-" + std::to_string(getpid());
        if (wl_display_add_socket(display, socket_name.c_str()) != 0) {
            std::cerr << "mock: add_socket failed\n";
        }
        setenv("WAYLAND_DISPLAY", socket_name.c_str(), 1);
        xkb_context* context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        xkb_keymap* map = xkb_keymap_new_from_names(context, nullptr, XKB_KEYMAP_COMPILE_NO_FLAGS);
        if (map) {
            char* text = xkb_keymap_get_as_string(map, XKB_KEYMAP_FORMAT_TEXT_V1);
            if (text) {
                keymap = text;
                free(text);
            }
            xkb_keymap_unref(map);
        }
        xkb_context_unref(context);
        add_globals();
        thread = std::thread([this] { loop(); });
    }

    void stop()
    {
        running = false;
        if (thread.joinable()) {
            thread.join();
        }
        if (display) {
            wl_display_destroy(display);
            display = nullptr;
        }
        for (auto* surf : mock_surfaces) {
            delete surf;
        }
        mock_surfaces.clear();
    }

    void loop();
    void add_globals();
    void send_locked();
    void send_keys(const std::vector<uint32_t>& keys);
    void run_scripted_input();
};

Mock* mock_from(wl_resource* resource)
{
    return static_cast<Mock*>(wl_resource_get_user_data(resource));
}

void bind_tagged(wl_client* client, void* data, uint32_t version, uint32_t id);
void compositor_release(wl_client*, wl_resource* resource);
const struct wl_output_interface kOutput{compositor_release};

void surface_commit(wl_client* client, wl_resource* resource)
{
    auto* surf = static_cast<MockSurface*>(wl_resource_get_user_data(resource));
    auto* mock = surf->mock;
    if (surf->lock_surf != nullptr) {
        if (!surf->acked || surf->acked_serial != surf->configured_serial) {
            ++mock->protocol_violations;
        }
        const int logical_w = surf->attached_w / std::max(1, surf->buffer_scale);
        const int logical_h = surf->attached_h / std::max(1, surf->buffer_scale);
        if (logical_w != surf->configured_w || logical_h != surf->configured_h) {
            ++mock->protocol_violations;
        }
    }
    if (surf->pending_buffer != nullptr) {
        wl_buffer_send_release(surf->pending_buffer);
        surf->pending_buffer = nullptr;
    }
    const int seen = ++mock->commits;
    if (seen >= mock->output_count && !mock->lock_immediately && !mock->locked_sent.load()) {
        mock->send_locked();
    }
    if (mock->hotplug_on_commit && mock->locked_sent.load()) {
        if (!mock->hotplug_added && seen >= mock->output_count) {
            mock->hotplug_added = true;
            mock->tags.push_back(Mock::Tagged{mock, &wl_output_interface, &kOutput, "HDMI-A-2", 800, 600});
            mock->extra_output_global =
                wl_global_create(mock->display, &wl_output_interface, 4, &mock->tags.back(), bind_tagged);
            return;
        }
        if (mock->hotplug_added && !mock->hotplug_removed && seen >= mock->output_count + 1) {
            mock->hotplug_removed = true;
            if (mock->extra_output_global != nullptr) {
                wl_global_destroy(mock->extra_output_global);
                mock->extra_output_global = nullptr;
            }
            mock->run_scripted_input();
            return;
        }
    }
    if (!mock->hotplug_on_commit && seen >= mock->output_count && mock->locked_sent.load() && !mock->action_triggered) {
        mock->action_triggered = true;
        if (mock->disconnect_after_lock) {
            mock->disconnect_client = client;
            return;
        }
        mock->run_scripted_input();
    }
}

void surface_destroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void surface_attach(wl_client*, wl_resource* resource, wl_resource* buffer, int32_t, int32_t)
{
    auto* surf = static_cast<MockSurface*>(wl_resource_get_user_data(resource));
    surf->pending_buffer = buffer;
    if (buffer != nullptr) {
        auto* buf = static_cast<MockBuffer*>(wl_resource_get_user_data(buffer));
        surf->attached_w = buf->width;
        surf->attached_h = buf->height;
    } else {
        surf->attached_w = 0;
        surf->attached_h = 0;
    }
}

void surface_damage(wl_client*, wl_resource*, int32_t, int32_t, int32_t, int32_t) {}
void surface_frame(wl_client* client, wl_resource*, uint32_t callback)
{
    wl_resource* done = wl_resource_create(client, &wl_callback_interface, 1, callback);
    if (done) {
        wl_callback_send_done(done, 0);
        wl_resource_destroy(done);
    }
}
void surface_region(wl_client*, wl_resource*, wl_resource*) {}
void surface_transform(wl_client*, wl_resource*, int32_t) {}
void surface_scale(wl_client*, wl_resource* resource, int32_t scale)
{
    auto* surf = static_cast<MockSurface*>(wl_resource_get_user_data(resource));
    surf->buffer_scale = scale;
}
void surface_offset(wl_client*, wl_resource*, int32_t, int32_t) {}

const struct wl_surface_interface kSurface{
    surface_destroy, surface_attach, surface_damage, surface_frame, surface_region, surface_region,
    surface_commit,  surface_transform, surface_scale, surface_damage, surface_offset, surface_frame,
};

void compositor_surface(wl_client* client, wl_resource* resource, uint32_t id)
{
    auto* mock = mock_from(resource);
    const uint32_t version = wl_resource_get_version(resource);
    wl_resource* surface = wl_resource_create(client, &wl_surface_interface, static_cast<int>(version), id);
    auto* surf = new MockSurface();
    surf->mock = mock;
    surf->wl_surf = surface;
    mock->mock_surfaces.push_back(surf);
    wl_resource_set_implementation(surface, &kSurface, surf, nullptr);
}
void region_destroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}
void region_rect(wl_client*, wl_resource*, int32_t, int32_t, int32_t, int32_t) {}
const struct wl_region_interface kRegion{region_destroy, region_rect, region_rect};

void compositor_region_real(wl_client* client, wl_resource*, uint32_t id)
{
    wl_resource* region = wl_resource_create(client, &wl_region_interface, 1, id);
    wl_resource_set_implementation(region, &kRegion, nullptr, nullptr);
}
void compositor_release(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}
const struct wl_compositor_interface kCompositor{compositor_surface, compositor_region_real, compositor_release};

void buffer_destroy_resource(wl_resource* resource)
{
    delete static_cast<MockBuffer*>(wl_resource_get_user_data(resource));
}
void buffer_destroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}
const struct wl_buffer_interface kBuffer{buffer_destroy};

void pool_create(wl_client* client, wl_resource*, uint32_t id, int32_t, int32_t width, int32_t height, int32_t,
                 uint32_t)
{
    wl_resource* buffer = wl_resource_create(client, &wl_buffer_interface, 1, id);
    auto* info = new MockBuffer{width, height};
    wl_resource_set_implementation(buffer, &kBuffer, info, buffer_destroy_resource);
}
void pool_destroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}
void pool_resize(wl_client*, wl_resource*, int32_t) {}
const struct wl_shm_pool_interface kPool{pool_create, pool_destroy, pool_resize};

void shm_pool(wl_client* client, wl_resource* resource, uint32_t id, int32_t fd, int32_t)
{
    close(fd);
    wl_resource* pool = wl_resource_create(client, &wl_shm_pool_interface, 1, id);
    wl_resource_set_implementation(pool, &kPool, wl_resource_get_user_data(resource), nullptr);
}
void shm_release(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}
const struct wl_shm_interface kShm{shm_pool, shm_release};

void keyboard_release(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}
const struct wl_keyboard_interface kKeyboard{keyboard_release};
void pointer_cursor(wl_client*, wl_resource*, uint32_t, wl_resource*, int32_t, int32_t) {}
const struct wl_pointer_interface kPointer{pointer_cursor, keyboard_release};

void seat_keyboard(wl_client* client, wl_resource* resource, uint32_t id)
{
    auto* mock = mock_from(resource);
    const uint32_t version = wl_resource_get_version(resource);
    wl_resource* keyboard = wl_resource_create(client, &wl_keyboard_interface, static_cast<int>(version), id);
    wl_resource_set_implementation(keyboard, &kKeyboard, mock, nullptr);
    mock->keyboard = keyboard;
    if (version >= WL_KEYBOARD_REPEAT_INFO_SINCE_VERSION) {
        wl_keyboard_send_repeat_info(keyboard, 40, 50);
    }
    if (mock->keymap.empty()) {
        return;
    }
    int fd = memfd_create("keymap", MFD_CLOEXEC);
    if (fd < 0) {
        return;
    }
    std::string text = mock->keymap;
    text.push_back('\0');
    if (ftruncate(fd, static_cast<off_t>(text.size())) == 0) {
        if (write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size())) {
            wl_keyboard_send_keymap(keyboard, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd,
                                    static_cast<uint32_t>(text.size()));
        }
    }
    close(fd);
}
void seat_pointer(wl_client* client, wl_resource*, uint32_t id)
{
    wl_resource* pointer = wl_resource_create(client, &wl_pointer_interface, 1, id);
    wl_resource_set_implementation(pointer, &kPointer, nullptr, nullptr);
}
void seat_touch(wl_client*, wl_resource*, uint32_t) {}
void seat_release(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}
const struct wl_seat_interface kSeat{seat_pointer, seat_keyboard, seat_touch, seat_release};

void bind_tagged(wl_client* client, void* data, uint32_t version, uint32_t id)
{
    auto* tagged = static_cast<Mock::Tagged*>(data);
    wl_resource* resource = wl_resource_create(client, tagged->interface, version, id);
    wl_resource_set_implementation(resource, tagged->implementation, tagged->mock, nullptr);
    if (tagged->interface == &wl_output_interface) {
        wl_output_send_geometry(resource, 0, 0, 300, 190, WL_OUTPUT_SUBPIXEL_UNKNOWN, "latch", "mock",
                                WL_OUTPUT_TRANSFORM_NORMAL);
        wl_output_send_mode(resource, WL_OUTPUT_MODE_CURRENT, tagged->width, tagged->height, 60000);
        if (version >= WL_OUTPUT_SCALE_SINCE_VERSION) {
            wl_output_send_scale(resource, 1);
        }
        if (version >= WL_OUTPUT_NAME_SINCE_VERSION) {
            wl_output_send_name(resource, tagged->output_name);
        }
        if (version >= WL_OUTPUT_DONE_SINCE_VERSION) {
            wl_output_send_done(resource);
        }
    }
    if (tagged->interface == &wl_shm_interface) {
        wl_shm_send_format(resource, WL_SHM_FORMAT_XRGB8888);
    }
    if (tagged->interface == &wl_seat_interface) {
        wl_seat_send_capabilities(resource, WL_SEAT_CAPABILITY_KEYBOARD | WL_SEAT_CAPABILITY_POINTER);
        if (version >= WL_SEAT_NAME_SINCE_VERSION) {
            wl_seat_send_name(resource, "seat0");
        }
    }
}

void lock_destroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void lock_surface_ack(wl_client*, wl_resource* resource, uint32_t serial)
{
    auto* surf = static_cast<MockSurface*>(wl_resource_get_user_data(resource));
    if (serial != surf->configured_serial) {
        ++surf->mock->protocol_violations;
    }
    surf->acked = true;
    surf->acked_serial = serial;
}

const struct ext_session_lock_surface_v1_interface kLockSurface{lock_destroy, lock_surface_ack};

void lock_get_surface(wl_client* client, wl_resource* resource, uint32_t id, wl_resource* wl_surf_res, wl_resource*)
{
    auto* mock = mock_from(resource);
    auto* surf = static_cast<MockSurface*>(wl_resource_get_user_data(wl_surf_res));
    wl_resource* lock_surf = wl_resource_create(client, &ext_session_lock_surface_v1_interface, 1, id);
    surf->lock_surf = lock_surf;
    wl_resource_set_implementation(lock_surf, &kLockSurface, surf, nullptr);
    ++mock->surfaces;
    surf->configured_serial = mock->next_serial++;
    surf->configured_w = 640;
    surf->configured_h = 480;
    ext_session_lock_surface_v1_send_configure(lock_surf, surf->configured_serial, 640, 480);
}

void lock_unlock(wl_client*, wl_resource* resource)
{
    auto* mock = mock_from(resource);
    mock->unlocked = true;
    mock->lock_resource = nullptr;
    wl_resource_destroy(resource);
}

const struct ext_session_lock_v1_interface kLock{lock_destroy, lock_get_surface, lock_unlock};

void manager_destroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}

void manager_lock(wl_client* client, wl_resource* resource, uint32_t id)
{
    auto* mock = mock_from(resource);
    wl_resource* lock = wl_resource_create(client, &ext_session_lock_v1_interface, 1, id);
    wl_resource_set_implementation(lock, &kLock, mock, nullptr);
    if (mock->lock_resource || mock->reject) {
        ext_session_lock_v1_send_finished(lock);
        return;
    }
    mock->lock_resource = lock;
    if (mock->lock_immediately) {
        mock->locked_before_any_commit = mock->commits.load() == 0;
        mock->send_locked();
    }
}

const struct ext_session_lock_manager_v1_interface kManager{manager_destroy, manager_lock};

void Mock::send_locked()
{
    if (locked_sent || !lock_resource) {
        return;
    }
    ext_session_lock_v1_send_locked(lock_resource);
    locked_sent = true;
}

void Mock::send_keys(const std::vector<uint32_t>& keys)
{
    for (uint32_t key : keys) {
        wl_keyboard_send_key(keyboard, next_serial++, 1, key, WL_KEYBOARD_KEY_STATE_PRESSED);
        wl_keyboard_send_key(keyboard, next_serial++, 2, key, WL_KEYBOARD_KEY_STATE_RELEASED);
    }
}

void Mock::run_scripted_input()
{
    if (!keyboard || !type_password) {
        return;
    }
    type_password = false;
    if (!mock_surfaces.empty() && mock_surfaces.front()->wl_surf != nullptr) {
        wl_array empty;
        wl_array_init(&empty);
        wl_keyboard_send_enter(keyboard, next_serial++, mock_surfaces.front()->wl_surf, &empty);
        wl_array_release(&empty);
    }
    wl_keyboard_send_modifiers(keyboard, next_serial++, 0, 0, 0, 0);

    // Keycodes (evdev): s=31 e=18 c=46 r=19 t=20 a=30 u=22 BackSpace=14 Enter=28
    if (type_wrong_first) {
        send_keys({30, 30, 28});
        wl_display_flush_clients(display);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    if (type_ctrl_u_caps) {
        // Type garbage, then press Ctrl+U with Caps Lock locked (mod mask: Ctrl=4, Lock=2).
        send_keys({30, 30, 30});
        wl_keyboard_send_modifiers(keyboard, next_serial++, 4, 0, 2, 0);
        send_keys({22});
        wl_keyboard_send_modifiers(keyboard, next_serial++, 0, 0, 0, 0);
    }
    if (test_repeat) {
        // Type "secret" + "aaa", then hold BackSpace (key 14) long enough to repeat >= 3 times.
        send_keys({31, 18, 46, 19, 18, 20, 30, 30, 30});
        wl_keyboard_send_key(keyboard, next_serial++, 1, 14, WL_KEYBOARD_KEY_STATE_PRESSED);
        wl_display_flush_clients(display);
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        wl_keyboard_send_key(keyboard, next_serial++, 2, 14, WL_KEYBOARD_KEY_STATE_RELEASED);
        // Clear and type "secret" in case repeat deleted more than 3 chars, or wait:
        // we verify repeat deleted > 1 char in the test auth callback!
        send_keys({28});
        return;
    }
    send_keys({31, 18, 46, 19, 18, 20, 28});
}

void Mock::add_globals()
{
    tags.clear();
    tags.reserve(16);
    auto add = [this](const wl_interface* interface, const void* implementation, int version, const char* name,
                      int width, int height) {
        tags.push_back(Tagged{this, interface, implementation, name, width, height});
        wl_global_create(display, interface, version, &tags.back(), bind_tagged);
    };
    add(&wl_compositor_interface, &kCompositor, 6, nullptr, 0, 0);
    add(&wl_shm_interface, &kShm, 1, nullptr, 0, 0);
    add(&wl_seat_interface, &kSeat, 5, nullptr, 0, 0);
    add(&ext_session_lock_manager_v1_interface, &kManager, 1, nullptr, 0, 0);
    const char* names[] = {"DP-1", "HDMI-A-1"};
    for (int i = 0; i < output_count && i < 2; ++i) {
        add(&wl_output_interface, &kOutput, 4, names[i], 640, 480);
    }
}

void Mock::loop()
{
    while (running) {
        wl_display_flush_clients(display);
        wl_event_loop_dispatch(wl_display_get_event_loop(display), 10);
        if (disconnect_client != nullptr) {
            wl_client* target = disconnect_client;
            disconnect_client = nullptr;
            wl_client_destroy(target);
            running = false;
        }
    }
    wl_display_terminate(display);
}

std::filesystem::path make_runtime()
{
    std::string pattern = (std::filesystem::temp_directory_path() / "latch-wayland-test-XXXXXX").string();
    char* created = mkdtemp(pattern.data());
    CHECK(created != nullptr);
    const std::filesystem::path path = created != nullptr ? std::filesystem::path(created) : std::filesystem::path{};
    if (!path.empty()) {
        std::filesystem::permissions(path, std::filesystem::perms::owner_all);
    }
    return path;
}

void test_round_trip(bool immediate, int outputs, bool hotplug, bool wrong_first, bool ctrl_u_caps)
{
    const auto runtime = make_runtime();
    Mock mock;
    mock.lock_immediately = immediate;
    mock.output_count = outputs;
    mock.hotplug_on_commit = hotplug;
    mock.type_wrong_first = wrong_first;
    mock.type_ctrl_u_caps = ctrl_u_caps;
    mock.start(runtime);
    int ready_pipe[2] = {-1, -1};
    CHECK(pipe(ready_pipe) == 0);
    int attempts = 0;
    latch::SessionRequest request;
    request.ready_fd = ready_pipe[1];
    request.authenticate = [&](std::string_view password) {
        ++attempts;
        return password == "secret";
    };
    request.paint = [](const latch::PaintRequest& paint, uint8_t* pixels, int stride) {
        for (int y = 0; y < paint.height; ++y) {
            auto* row = pixels + static_cast<size_t>(y) * static_cast<size_t>(stride);
            for (int x = 0; x < paint.width; ++x) {
                row[x * 4 + 0] = 0x1e;
                row[x * 4 + 1] = 0x1c;
                row[x * 4 + 2] = 0x1a;
                row[x * 4 + 3] = 0xff;
            }
        }
    };
    const int code = latch::run_session(request);
    char ready = 0;
    fd_set set;
    FD_ZERO(&set);
    FD_SET(ready_pipe[0], &set);
    timeval wait{2, 0};
    if (select(ready_pipe[0] + 1, &set, nullptr, nullptr, &wait) == 1) {
        CHECK(read(ready_pipe[0], &ready, 1) == 1);
    } else {
        std::cerr << "ready fd timed out\n";
        CHECK(false);
    }
    CHECK(ready == '\n');
    close(ready_pipe[0]);
    close(ready_pipe[1]);
    CHECK(code == 0);
    CHECK(mock.unlocked.load());
    CHECK(mock.protocol_violations.load() == 0);
    if (immediate) {
        CHECK(mock.locked_before_any_commit.load());
    }
    if (wrong_first) {
        CHECK(attempts == 2);
    }
    if (hotplug) {
        CHECK(mock.hotplug_added);
        CHECK(mock.hotplug_removed);
    }
    mock.stop();
    std::filesystem::remove_all(runtime);
}

void test_key_repeat()
{
    const auto runtime = make_runtime();
    Mock mock;
    mock.test_repeat = true;
    mock.start(runtime);
    std::string received;
    latch::SessionRequest request;
    request.authenticate = [&](std::string_view password) {
        received = std::string(password);
        return true;
    };
    const int code = latch::run_session(request);
    CHECK(code == 0);
    // "secretaaa" is 9 chars; holding BackSpace for 250ms at 40/s after 50ms
    // delay must delete multiple characters (leaving strictly fewer than 8).
    CHECK(received.size() < 8);
    CHECK(mock.protocol_violations.load() == 0);
    mock.stop();
    std::filesystem::remove_all(runtime);
}

void test_unlock_fd()
{
    const auto runtime = make_runtime();
    Mock mock;
    mock.type_password = false;
    mock.start(runtime);
    int unlock_pipe[2] = {-1, -1};
    CHECK(pipe(unlock_pipe) == 0);
    latch::SessionRequest request;
    request.unlock_fd = unlock_pipe[0];
    request.on_ready = [&] {
        const char u = 'U';
        CHECK(write(unlock_pipe[1], &u, 1) == 1);
    };
    const int code = latch::run_session(request);
    close(unlock_pipe[0]);
    close(unlock_pipe[1]);
    CHECK(code == 0);
    CHECK(mock.unlocked.load());
    mock.stop();
    std::filesystem::remove_all(runtime);
}

void test_compositor_disconnect()
{
    const auto runtime = make_runtime();
    Mock mock;
    mock.type_password = false;
    mock.disconnect_after_lock = true;
    mock.start(runtime);
    latch::SessionRequest request;
    const int code = latch::run_session(request);
    CHECK(code == 2);
    mock.stop();
    std::filesystem::remove_all(runtime);
}

void test_rejected_lock()
{
    const auto runtime = make_runtime();
    Mock mock;
    mock.reject = true;
    mock.type_password = false;
    mock.start(runtime);
    latch::SessionRequest denied;
    denied.require_lock = true;
    CHECK(latch::run_session(denied) == 1);
    latch::SessionRequest quiet;
    CHECK(latch::run_session(quiet) == 0);
    mock.stop();
    std::filesystem::remove_all(runtime);
}

} // namespace

int main()
{
    test_round_trip(false, 1, false, false, false);
    test_round_trip(true, 1, false, false, false);
    test_round_trip(false, 2, false, true, true);
    test_round_trip(false, 1, true, false, false);
    test_key_repeat();
    test_unlock_fd();
    test_compositor_disconnect();
    test_rejected_lock();
    if (latch_failures != 0) {
        std::cerr << latch_failures << " checks failed\n";
        return 1;
    }
    return 0;
}
