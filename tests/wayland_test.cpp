// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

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
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <iostream>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

struct OutputGlobal {
    const char* name = "DP-1";
    int width = 640;
    int height = 480;
};

struct Mock {
    wl_display* display = nullptr;
    bool lock_immediately = false;
    bool type_password = true;
    bool reject = false;
    bool replace_seat = false;
    bool seat_replaced = false;
    bool drop_frames = false;
    bool dismiss_notice = false;
    bool disconnect_during_notice = false;
    bool disconnect_when_covered = false;
    bool hotplug_during_notice = false;
    bool hotplug_done = false;
    int hotplug_waits = 0;
    bool commit_before_ack = false;
    wl_resource* delayed_lock_surface = nullptr;
    wl_resource* delayed_wl_surface = nullptr;
    std::unordered_set<wl_resource*> lock_wl_surfaces;
    std::unordered_set<wl_resource*> acked_wl_surfaces;
    std::unordered_map<wl_resource*, wl_resource*> lock_to_wl;
    // The configure each lock surface has not acknowledged yet.
    std::unordered_map<wl_resource*, uint32_t> pending_configure;
    uint32_t next_serial = 100;
    bool bad_ack = false;
    bool unlock_before_locked = false;
    int notice_frames_done = 0;
    int notice_frames_at_unlock = 0;
    std::string notice_text;
    int unlock_error = 0;
    bool unlock_disconnect = false;
    wl_client* lock_client = nullptr;
    bool notice_key_sent = false;
    std::atomic<bool> notice_painted{false};
    std::chrono::steady_clock::time_point notice_at{};
    std::chrono::steady_clock::time_point unlocked_at{};
    int output_count = 1;
    std::atomic<int> commits{0};
    std::atomic<bool> locked_sent{false};
    std::atomic<bool> locked_before_any_commit{false};
    std::atomic<bool> unlocked{false};
    std::atomic<bool> running{true};
    wl_resource* lock_resource = nullptr;
    wl_resource* keyboard = nullptr;
    wl_global* seat_global = nullptr;
    std::string keymap;
    std::vector<uint32_t> keys;
    std::vector<uint32_t> retry_keys;
    bool retry_sent = false;
    std::atomic<int> auth_attempts{0};
    // The client drops keys while it checks a password, so the second attempt
    // waits until the first failure is on screen.
    std::atomic<bool> failure_painted{false};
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

    void start(const std::filesystem::path& runtime)
    {
        setenv("XDG_RUNTIME_DIR", runtime.c_str(), 1);
        display = wl_display_create();
        if (wl_display_add_socket(display, "wayland-latch") != 0) {
            std::cerr << "mock: add_socket failed\n";
        }
        setenv("WAYLAND_DISPLAY", "wayland-latch", 1);
        if (keymap.empty()) {
            xkb_context* context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
            // The key codes below are for a US layout, whatever the host uses.
            const xkb_rule_names names{"evdev", "pc105", "us", "", ""};
            xkb_keymap* map = xkb_keymap_new_from_names(context, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
            if (map) {
                char* text = xkb_keymap_get_as_string(map, XKB_KEYMAP_FORMAT_TEXT_V1);
                if (text) {
                    keymap = text;
                    free(text);
                }
                xkb_keymap_unref(map);
            }
            xkb_context_unref(context);
        }
        add_globals();
        thread = std::thread([this] { loop(); });
    }

    void stop()
    {
        running = false;
        if (thread.joinable()) {
            thread.join();
        }
        CHECK(!bad_ack);
        CHECK(!unlock_before_locked);
        CHECK(!commit_before_ack);
        if (display) {
            wl_display_destroy(display);
            display = nullptr;
        }
    }

    void loop();
    void add_globals();
    void send_locked();
    void type_secret();
    void configure(wl_resource* lock_surface)
    {
        const uint32_t serial = next_serial++;
        pending_configure[lock_surface] = serial;
        ext_session_lock_surface_v1_send_configure(lock_surface, serial, 640, 480);
    }
};

Mock* mock_from(wl_resource* resource)
{
    return static_cast<Mock*>(wl_resource_get_user_data(resource));
}

void surface_commit(wl_client*, wl_resource* resource)
{
    auto* mock = mock_from(resource);
    if (mock != nullptr && mock->lock_wl_surfaces.contains(resource) &&
        !mock->acked_wl_surfaces.contains(resource)) {
        mock->commit_before_ack = true;
        wl_resource_post_error(resource, 0, "commit before configure ack");
        return;
    }
    const int seen = ++mock->commits;
    if (seen >= mock->output_count && mock->type_password && mock->locked_sent.load() &&
        (!mock->replace_seat || mock->seat_replaced)) {
        mock->type_secret();
    }
    if (seen >= mock->output_count && !mock->lock_immediately && !mock->locked_sent.load()) {
        mock->send_locked();
        if (mock->type_password) {
            mock->type_secret();
        }
    }
}

void surface_destroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}
void surface_attach(wl_client*, wl_resource*, wl_resource*, int32_t, int32_t) {}
void surface_damage(wl_client*, wl_resource*, int32_t, int32_t, int32_t, int32_t) {}
void surface_frame(wl_client* client, wl_resource* resource, uint32_t callback)
{
    auto* mock = mock_from(resource);
    wl_resource* done = wl_resource_create(client, &wl_callback_interface, 1, callback);
    if (done && mock != nullptr && mock->drop_frames) {
        return;
    }
    if (done) {
        wl_callback_send_done(done, 0);
        wl_resource_destroy(done);
        if (mock != nullptr && mock->notice_painted.load()) {
            ++mock->notice_frames_done;
        }
    }
}
void surface_region(wl_client*, wl_resource*, wl_resource*) {}
void surface_transform(wl_client*, wl_resource*, int32_t) {}
void surface_scale(wl_client*, wl_resource*, int32_t) {}
void surface_offset(wl_client*, wl_resource*, int32_t, int32_t) {}

const struct wl_surface_interface kSurface{
    surface_destroy, surface_attach, surface_damage, surface_frame, surface_region, surface_region,
    surface_commit,  surface_transform, surface_scale, surface_damage, surface_offset, surface_frame,
};

void compositor_surface(wl_client* client, wl_resource* resource, uint32_t id)
{
    const uint32_t version = wl_resource_get_version(resource);
    wl_resource* surface = wl_resource_create(client, &wl_surface_interface, static_cast<int>(version), id);
    wl_resource_set_implementation(surface, &kSurface, wl_resource_get_user_data(resource), nullptr);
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

void buffer_destroy(wl_client*, wl_resource* resource)
{
    wl_resource_destroy(resource);
}
const struct wl_buffer_interface kBuffer{buffer_destroy};

void pool_create(wl_client* client, wl_resource*, uint32_t id, int32_t, int32_t, int32_t, int32_t, uint32_t)
{
    wl_resource* buffer = wl_resource_create(client, &wl_buffer_interface, 1, id);
    wl_resource_set_implementation(buffer, &kBuffer, nullptr, nullptr);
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
const struct wl_output_interface kOutput{compositor_release};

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
    auto* mock = mock_from(resource);
    if (mock == nullptr) {
        return;
    }
    const auto expected = mock->pending_configure.find(resource);
    if (expected == mock->pending_configure.end() || expected->second != serial) {
        mock->bad_ack = true;
        wl_resource_post_error(resource, EXT_SESSION_LOCK_SURFACE_V1_ERROR_INVALID_SERIAL,
                               "ack of a configure that is not pending");
        return;
    }
    mock->pending_configure.erase(expected);
    const auto found = mock->lock_to_wl.find(resource);
    if (found != mock->lock_to_wl.end() && found->second != nullptr) {
        mock->acked_wl_surfaces.insert(found->second);
    }
}

const struct ext_session_lock_surface_v1_interface kLockSurface{lock_destroy, lock_surface_ack};

void lock_get_surface(wl_client* client, wl_resource* resource, uint32_t id, wl_resource* wl_surface, wl_resource*)
{
    auto* mock = mock_from(resource);
    wl_resource* surface = wl_resource_create(client, &ext_session_lock_surface_v1_interface, 1, id);
    wl_resource_set_implementation(surface, &kLockSurface, mock, nullptr);
    ++mock->surfaces;
    if (wl_surface != nullptr) {
        mock->lock_wl_surfaces.insert(wl_surface);
        mock->lock_to_wl[surface] = wl_surface;
    }
    if (mock->hotplug_during_notice && mock->hotplug_done && mock->delayed_lock_surface == nullptr) {
        mock->delayed_lock_surface = surface;
        mock->delayed_wl_surface = wl_surface;
        return;
    }
    mock->configure(surface);
}

void lock_unlock(wl_client*, wl_resource* resource)
{
    auto* mock = mock_from(resource);
    if (!mock->locked_sent.load()) {
        mock->unlock_before_locked = true;
        wl_resource_post_error(resource, EXT_SESSION_LOCK_V1_ERROR_INVALID_UNLOCK, "unlock before locked");
        return;
    }
    mock->unlocked_at = std::chrono::steady_clock::now();
    mock->notice_frames_at_unlock = mock->notice_frames_done;
    if (mock->unlock_disconnect && mock->lock_client != nullptr) {
        mock->unlocked = false;
        const int fd = wl_client_get_fd(mock->lock_client);
        if (fd >= 0) {
            shutdown(fd, SHUT_RDWR);
        }
        return;
    }
    if (mock->unlock_error != 0) {
        mock->unlocked = false;
        wl_resource_post_error(resource, static_cast<uint32_t>(mock->unlock_error), "unlock rejected");
        return;
    }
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
    mock->lock_client = client;
    wl_resource* lock = wl_resource_create(client, &ext_session_lock_v1_interface, 1, id);
    wl_resource_set_implementation(lock, &kLock, mock, nullptr);
    if (mock->lock_resource) {
        ext_session_lock_v1_send_finished(lock);
        return;
    }
    if (mock->reject) {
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

void Mock::type_secret()
{
    if (!keyboard || !type_password) {
        type_password = false;
        return;
    }
    type_password = false;
    wl_keyboard_send_modifiers(keyboard, 1, 0, 0, 0, 0);
    wl_array empty;
    wl_array_init(&empty);
    // The enter event needs a surface. The keyboard focus is informational
    // for this test; the client reads keys without using the surface.
    // Wayland requires a surface object. Use the lock resource's client and
    // skip enter when we have no surface resource handy: send keys anyway
    // after a dummy enter is impossible. Create enter only if we stored one.
    wl_array_release(&empty);
    const uint32_t fallback[] = {31, 18, 46, 19, 18, 20, 28};
    const uint32_t* sequence = keys.empty() ? fallback : keys.data();
    const std::size_t count = keys.empty() ? sizeof fallback / sizeof fallback[0] : keys.size();
    uint32_t serial = 1;
    for (std::size_t i = 0; i < count; ++i) {
        wl_keyboard_send_key(keyboard, serial, serial, sequence[i], WL_KEYBOARD_KEY_STATE_PRESSED);
        wl_keyboard_send_key(keyboard, serial + 1, serial, sequence[i], WL_KEYBOARD_KEY_STATE_RELEASED);
        serial += 2;
    }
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
    tags.push_back(Tagged{this, &wl_seat_interface, &kSeat, nullptr, 0, 0});
    seat_global = wl_global_create(display, &wl_seat_interface, 5, &tags.back(), bind_tagged);
    add(&ext_session_lock_manager_v1_interface, &kManager, 1, nullptr, 0, 0);
    const char* names[] = {"DP-1", "HDMI-A-1"};
    for (int i = 0; i < output_count && i < 2; ++i) {
        add(&wl_output_interface, &kOutput, 4, names[i], 640, 480);
    }
}

void Mock::loop()
{
    while (running) {
        if (replace_seat && locked_sent.load() && !seat_replaced && commits.load() > 0 && seat_global != nullptr) {
            wl_global_destroy(seat_global);
            keyboard = nullptr;
            tags.push_back(Tagged{this, &wl_seat_interface, &kSeat, nullptr, 0, 0});
            seat_global = wl_global_create(display, &wl_seat_interface, 5, &tags.back(), bind_tagged);
            seat_replaced = true;
        }
        if (replace_seat && seat_replaced && keyboard != nullptr && type_password && locked_sent.load()) {
            type_secret();
        }
        if (((disconnect_during_notice && notice_painted.load()) ||
             (disconnect_when_covered && locked_sent.load() && commits.load() > 0)) &&
            lock_client != nullptr) {
            const int fd = wl_client_get_fd(lock_client);
            if (fd >= 0) {
                shutdown(fd, SHUT_RDWR);
            }
            lock_client = nullptr;
        }
        if (hotplug_during_notice && notice_painted.load() && !hotplug_done) {
            hotplug_done = true;
            tags.push_back(Tagged{this, &wl_output_interface, &kOutput, "HDMI-A-1", 640, 480});
            wl_global_create(display, &wl_output_interface, 4, &tags.back(), bind_tagged);
        }
        if (delayed_lock_surface != nullptr && hotplug_done && commits.load() > 0) {
            // Give the client a turn to mishandle the unconfigured surface,
            // then send the configure the protocol requires.
            if (++hotplug_waits > 5) {
                configure(delayed_lock_surface);
                delayed_lock_surface = nullptr;
            }
        }
        if (!retry_keys.empty() && !retry_sent && !type_password && failure_painted.load() &&
            keyboard != nullptr) {
            uint32_t serial = 40;
            for (uint32_t key : retry_keys) {
                wl_keyboard_send_key(keyboard, serial, serial, key, WL_KEYBOARD_KEY_STATE_PRESSED);
                wl_keyboard_send_key(keyboard, serial + 1, serial, key, WL_KEYBOARD_KEY_STATE_RELEASED);
                serial += 2;
            }
            retry_sent = true;
        }
        if (dismiss_notice && notice_painted.load() && !notice_key_sent && keyboard != nullptr) {
            wl_keyboard_send_key(keyboard, 90, 90, 57, WL_KEYBOARD_KEY_STATE_PRESSED);
            wl_keyboard_send_key(keyboard, 91, 90, 57, WL_KEYBOARD_KEY_STATE_RELEASED);
            notice_key_sent = true;
        }
        wl_display_flush_clients(display);
        wl_event_loop_dispatch(wl_display_get_event_loop(display), 20);
    }
    wl_display_terminate(display);
}

std::filesystem::path make_runtime()
{
    return make_temp_dir("latch-wayland-test");
}

void test_round_trip(bool immediate, bool expiry_notice = false)
{
    const auto runtime = make_runtime();
    Mock mock;
    mock.lock_immediately = immediate;
    mock.output_count = 1;
    mock.start(runtime);
    int ready_pipe[2] = {-1, -1};
    CHECK(pipe(ready_pipe) == 0);
    latch::SessionRequest request;
    request.ready_fd = ready_pipe[1];
    request.authenticate = [expiry_notice](std::string_view password) {
        latch::AuthReply reply{password == "secret", {}};
        if (reply.ok && expiry_notice) {
            reply.message = "password expired, change it after unlocking";
        }
        return reply;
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
    if (immediate) {
        CHECK(mock.locked_before_any_commit.load());
    }
    mock.stop();
    std::filesystem::remove_all(runtime);
}

void test_failed_ready_write_still_unlocks()
{
    const auto runtime = make_runtime();
    Mock mock;
    mock.lock_immediately = true;
    mock.start(runtime);
    const int ready_fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    CHECK(ready_fd >= 0);
    latch::SessionRequest request;
    request.ready_fd = ready_fd;
    request.authenticate = [](std::string_view password) {
        return latch::AuthReply{password == "secret", {}};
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
    if (ready_fd >= 0) {
        close(ready_fd);
    }
    CHECK(code == 0);
    CHECK(mock.unlocked.load());
    mock.stop();
    std::filesystem::remove_all(runtime);
}

void test_full_ready_pipe_still_notifies()
{
    const auto runtime = make_runtime();
    Mock mock;
    mock.lock_immediately = true;
    mock.start(runtime);
    int ready_pipe[2] = {-1, -1};
    CHECK(pipe(ready_pipe) == 0);
    const int flags = fcntl(ready_pipe[1], F_GETFL);
    CHECK(flags >= 0);
    CHECK(fcntl(ready_pipe[1], F_SETFL, flags | O_NONBLOCK) == 0);
    char fill[4096];
    std::memset(fill, 'x', sizeof fill);
    while (write(ready_pipe[1], fill, sizeof fill) > 0) {
    }
    CHECK(errno == EAGAIN || errno == EWOULDBLOCK);
    std::atomic<bool> notified{false};
    latch::SessionRequest request;
    request.ready_fd = ready_pipe[1];
    request.on_ready = [&] { notified = true; };
    request.authenticate = [](std::string_view password) {
        return latch::AuthReply{password == "secret", {}};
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
    int code = -1;
    std::thread session([&] { code = latch::run_session(request); });
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!notified.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(notified.load());
    char drain[4096];
    const int read_flags = fcntl(ready_pipe[0], F_GETFL);
    CHECK(fcntl(ready_pipe[0], F_SETFL, read_flags | O_NONBLOCK) == 0);
    bool saw_ready = false;
    const auto drain_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (!saw_ready && std::chrono::steady_clock::now() < drain_deadline) {
        const ssize_t got = read(ready_pipe[0], drain, sizeof drain);
        if (got > 0) {
            for (ssize_t i = 0; i < got; ++i) {
                if (drain[i] == '\n') {
                    saw_ready = true;
                }
            }
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    CHECK(saw_ready);
    session.join();
    CHECK(code == 0);
    close(ready_pipe[0]);
    close(ready_pipe[1]);
    CHECK(mock.unlocked.load());
    mock.stop();
    std::filesystem::remove_all(runtime);
}

void test_failed_auth_notify_still_unlocks()
{
    const auto runtime = make_runtime();
    Mock mock;
    mock.lock_immediately = true;
    mock.start(runtime);
    latch::SessionRequest request;
    request.fail_auth_notify = true;
    request.authenticate = [](std::string_view password) {
        return latch::AuthReply{password == "secret", {}};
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
    CHECK(code == 0);
    CHECK(mock.unlocked.load());
    mock.stop();
    std::filesystem::remove_all(runtime);
}

std::string long_key_keymap()
{
    const std::string symbols = "key <Q> { [ { a, b, c, d, e, f, g, h, i, j } ] };\n";
    std::string wide = "key <W> { [ { ";
    const char* letters = "abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz0123456789ABCD";
    for (int i = 0; letters[i] != '\0'; ++i) {
        if (i != 0) {
            wide += ", ";
        }
        wide += letters[i];
    }
    wide += " } ] };\n";
    return "xkb_keymap {\n"
           "xkb_keycodes \"latch\" { minimum = 8; maximum = 255; <Q> = 24; <W> = 25; <RTRN> = 36; };\n"
           "xkb_types \"latch\" { include \"complete\" };\n"
           "xkb_compatibility \"latch\" { include \"complete\" };\n"
           "xkb_symbols \"latch\" {\n" +
           symbols + wide +
           "key <RTRN> { [ Return ] };\n"
           "};\n"
           "};\n";
}

void test_long_key_utf8()
{
    const auto runtime = make_runtime();
    Mock mock;
    mock.lock_immediately = true;
    mock.keymap = long_key_keymap();
    mock.keys = {16, 17, 28};
    mock.start(runtime);
    const std::string expect =
        std::string("abcdefghij") + "abcdefghijklmnopqrstuvwxyzabcdefghijklmnopqrstuvwxyz0123456789ABCD";
    latch::SessionRequest request;
    request.authenticate = [expect](std::string_view password) {
        return latch::AuthReply{password == expect, {}};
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
    CHECK(expect.size() > 64);
    CHECK(latch::run_session(request) == 0);
    CHECK(mock.unlocked.load());
    mock.stop();
    std::filesystem::remove_all(runtime);
}

std::string named_keymap(const char* layout, const char* variant)
{
    xkb_context* context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    xkb_rule_names names{};
    names.layout = layout;
    names.variant = variant;
    xkb_keymap* map = xkb_keymap_new_from_names(context, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
    std::string text;
    if (map != nullptr) {
        char* raw = xkb_keymap_get_as_string(map, XKB_KEYMAP_FORMAT_TEXT_V1);
        if (raw != nullptr) {
            text = raw;
            free(raw);
        }
        xkb_keymap_unref(map);
    }
    xkb_context_unref(context);
    return text;
}

void run_typed_password(Mock& mock, const std::filesystem::path& runtime, const std::string& expect)
{
    mock.start(runtime);
    latch::SessionRequest request;
    request.authenticate = [expect](std::string_view password) {
        return latch::AuthReply{password == expect, {}};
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
    CHECK(latch::run_session(request) == 0);
    CHECK(mock.unlocked.load());
    mock.stop();
}

void test_dead_key_compose()
{
    setenv("LC_ALL", "en_US.UTF-8", 1);
    const auto runtime = make_runtime();
    Mock mock;
    mock.lock_immediately = true;
    mock.keymap = named_keymap("us", "intl");
    CHECK(!mock.keymap.empty());
    mock.keys = {40, 18, 28};
    run_typed_password(mock, runtime, "\xc3\xa9");
    std::filesystem::remove_all(runtime);
}

void test_auth_resets_pending_compose()
{
    setenv("LC_ALL", "en_US.UTF-8", 1);
    const auto runtime = make_runtime();
    Mock mock;
    mock.lock_immediately = true;
    mock.keymap = named_keymap("us", "intl");
    CHECK(!mock.keymap.empty());
    // Dead acute, then Enter with the composition still pending.
    mock.keys = {40, 28};
    mock.retry_keys = {18, 28};
    mock.start(runtime);
    latch::SessionRequest request;
    request.authenticate = [&mock](std::string_view password) {
        const int attempt = ++mock.auth_attempts;
        if (attempt == 1) {
            return latch::AuthReply{false, {}};
        }
        return latch::AuthReply{password == "e", {}};
    };
    request.paint = [&mock](const latch::PaintRequest& paint, uint8_t* pixels, int stride) {
        if (paint.failed && !paint.checking) {
            mock.failure_painted = true;
        }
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
    CHECK(latch::run_session(request) == 0);
    CHECK(mock.auth_attempts.load() == 2);
    CHECK(mock.unlocked.load());
    mock.stop();
    std::filesystem::remove_all(runtime);
}

void test_cancelled_compose_adds_nothing()
{
    setenv("LC_ALL", "en_US.UTF-8", 1);
    const auto runtime = make_runtime();
    Mock mock;
    mock.lock_immediately = true;
    mock.keymap = named_keymap("us", "intl");
    // dead acute, then x (cancels and adds nothing), then e, then Enter.
    mock.keys = {40, 45, 18, 28};
    run_typed_password(mock, runtime, "e");
    std::filesystem::remove_all(runtime);
}

void test_seat_replacement_unlocks()
{
    const auto runtime = make_runtime();
    Mock mock;
    mock.lock_immediately = true;
    mock.replace_seat = true;
    mock.start(runtime);
    latch::SessionRequest request;
    request.authenticate = [](std::string_view password) {
        return latch::AuthReply{password == "secret", {}};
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
    CHECK(latch::run_session(request) == 0);
    CHECK(mock.unlocked.load());
    CHECK(mock.seat_replaced);
    mock.stop();
    std::filesystem::remove_all(runtime);
}

void test_expiry_notice_hold(bool dismiss, bool drop_frames)
{
    const auto runtime = make_runtime();
    Mock mock;
    mock.lock_immediately = true;
    mock.dismiss_notice = dismiss;
    mock.drop_frames = drop_frames;
    mock.start(runtime);
    latch::SessionRequest request;
    request.authenticate = [](std::string_view password) {
        latch::AuthReply reply{password == "secret", {}};
        if (reply.ok) {
            reply.message = "password expired, change it after unlocking";
        }
        return reply;
    };
    request.paint = [&mock](const latch::PaintRequest& paint, uint8_t* pixels, int stride) {
        if (paint.fail_message.find("password expired") != std::string::npos && !mock.notice_painted.load()) {
            mock.notice_at = std::chrono::steady_clock::now();
            mock.notice_text = paint.fail_message;
            mock.notice_painted = true;
        }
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
    CHECK(latch::run_session(request) == 0);
    CHECK(mock.unlocked.load());
    CHECK(mock.notice_painted.load());
    CHECK(mock.notice_text == "password expired, change it after unlocking");
    if (!drop_frames) {
        // The notice reached the screen before the compositor saw the unlock.
        CHECK(mock.notice_frames_at_unlock > 0);
    }
    const auto held = mock.unlocked_at - mock.notice_at;
    if (dismiss) {
        CHECK(held < std::chrono::seconds(2));
        CHECK(mock.notice_key_sent);
    } else {
        CHECK(held >= std::chrono::milliseconds(1900));
    }
    mock.stop();
    std::filesystem::remove_all(runtime);
}

void test_notice_dispatch_failure_is_not_unlock()
{
    const auto runtime = make_runtime();
    Mock mock;
    mock.lock_immediately = true;
    mock.disconnect_during_notice = true;
    mock.start(runtime);
    bool unlocked_cb = false;
    latch::SessionRequest request;
    request.authenticate = [](std::string_view password) {
        latch::AuthReply reply{password == "secret", {}};
        if (reply.ok) {
            reply.message = "password expired, change it after unlocking";
        }
        return reply;
    };
    request.on_unlock = [&] { unlocked_cb = true; };
    request.paint = [&mock](const latch::PaintRequest& paint, uint8_t* pixels, int stride) {
        if (paint.fail_message.find("password expired") != std::string::npos) {
            mock.notice_painted = true;
        }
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
    CHECK(latch::run_session(request) == 2);
    CHECK(!unlocked_cb);
    CHECK(!mock.unlocked.load());
    mock.stop();
    std::filesystem::remove_all(runtime);
}

void test_disconnect_while_covered_is_not_unlock()
{
    const auto runtime = make_runtime();
    Mock mock;
    mock.lock_immediately = true;
    mock.type_password = false;
    mock.disconnect_when_covered = true;
    mock.start(runtime);
    bool unlocked_cb = false;
    latch::SessionRequest request;
    request.on_unlock = [&] { unlocked_cb = true; };
    CHECK(latch::run_session(request) == 2);
    CHECK(!unlocked_cb);
    CHECK(!mock.unlocked.load());
    mock.stop();
    std::filesystem::remove_all(runtime);
}

void test_notice_hotplug_waits_for_configure()
{
    const auto runtime = make_runtime();
    Mock mock;
    mock.lock_immediately = true;
    mock.hotplug_during_notice = true;
    mock.start(runtime);
    latch::SessionRequest request;
    request.authenticate = [](std::string_view password) {
        latch::AuthReply reply{password == "secret", {}};
        if (reply.ok) {
            reply.message = "password expired, change it after unlocking";
        }
        return reply;
    };
    request.paint = [&mock](const latch::PaintRequest& paint, uint8_t* pixels, int stride) {
        if (paint.fail_message.find("password expired") != std::string::npos) {
            mock.notice_painted = true;
        }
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
    CHECK(latch::run_session(request) == 0);
    CHECK(mock.hotplug_done);
    CHECK(!mock.commit_before_ack);
    CHECK(mock.unlocked.load());
    mock.stop();
    std::filesystem::remove_all(runtime);
}

void test_unlock_protocol(int unlock_error, bool disconnect, int expect_code, bool expect_unlock)
{
    const auto runtime = make_runtime();
    Mock mock;
    mock.lock_immediately = true;
    mock.unlock_error = unlock_error;
    mock.unlock_disconnect = disconnect;
    mock.start(runtime);
    bool unlocked_cb = false;
    latch::SessionRequest request;
    request.authenticate = [](std::string_view password) {
        return latch::AuthReply{password == "secret", {}};
    };
    request.on_unlock = [&] { unlocked_cb = true; };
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
    CHECK(code == expect_code);
    CHECK(unlocked_cb == expect_unlock);
    mock.stop();
    std::filesystem::remove_all(runtime);
}

void test_unlock_fd_unlocks_without_password()
{
    const auto runtime = make_runtime();
    Mock mock;
    mock.lock_immediately = true;
    mock.type_password = false;
    mock.start(runtime);
    int unlock_pipe[2] = {-1, -1};
    CHECK(pipe(unlock_pipe) == 0);
    latch::SessionRequest request;
    request.unlock_fd = unlock_pipe[0];
    request.authenticate = [](std::string_view) { return latch::AuthReply{false, {}}; };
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
    std::thread writer([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        const char byte = 'u';
        CHECK(write(unlock_pipe[1], &byte, 1) == 1);
    });
    CHECK(latch::run_session(request) == 0);
    writer.join();
    close(unlock_pipe[0]);
    close(unlock_pipe[1]);
    CHECK(mock.unlocked.load());
    mock.stop();
    std::filesystem::remove_all(runtime);
}

// The daemon ends the coverage when on_unlock runs, so an unlock that arrives
// during a slow PAM check must report it before that check returns.
void test_unlock_fd_reports_before_authentication_ends()
{
    const auto runtime = make_runtime();
    Mock mock;
    mock.lock_immediately = true;
    mock.start(runtime);
    int unlock_pipe[2] = {-1, -1};
    CHECK(pipe(unlock_pipe) == 0);
    std::atomic<bool> auth_returned{false};
    bool reported = false;
    bool reported_first = false;
    latch::SessionRequest request;
    request.unlock_fd = unlock_pipe[0];
    request.authenticate = [&](std::string_view) {
        const char byte = 'u';
        CHECK(write(unlock_pipe[1], &byte, 1) == 1);
        std::this_thread::sleep_for(std::chrono::seconds(2));
        auth_returned = true;
        return latch::AuthReply{false, {}};
    };
    request.on_unlock = [&] {
        reported = true;
        reported_first = !auth_returned.load() && mock.unlocked.load();
    };
    CHECK(latch::run_session(request) == 0);
    CHECK(auth_returned.load());
    CHECK(reported);
    CHECK(reported_first);
    close(unlock_pipe[0]);
    close(unlock_pipe[1]);
    mock.stop();
    std::filesystem::remove_all(runtime);
}

void test_closed_unlock_fd_does_not_spin()
{
    const auto runtime = make_runtime();
    Mock mock;
    mock.lock_immediately = true;
    mock.start(runtime);
    int unlock_pipe[2] = {-1, -1};
    CHECK(pipe(unlock_pipe) == 0);
    close(unlock_pipe[1]);
    latch::SessionRequest request;
    request.unlock_fd = unlock_pipe[0];
    // The session thread waits here with the daemon's end already closed.
    request.authenticate = [](std::string_view password) {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        return latch::AuthReply{password == "secret", {}};
    };
    timespec before{};
    timespec after{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &before);
    CHECK(latch::run_session(request) == 0);
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &after);
    const double used = static_cast<double>(after.tv_sec - before.tv_sec) +
                        static_cast<double>(after.tv_nsec - before.tv_nsec) / 1e9;
    CHECK(used < 1.0);
    CHECK(mock.unlocked.load());
    close(unlock_pipe[0]);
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
    test_round_trip(false);
    test_round_trip(true);
    test_round_trip(false, true);
    test_failed_ready_write_still_unlocks();
    test_full_ready_pipe_still_notifies();
    test_failed_auth_notify_still_unlocks();
    test_long_key_utf8();
    test_dead_key_compose();
    test_auth_resets_pending_compose();
    test_cancelled_compose_adds_nothing();
    test_seat_replacement_unlocks();
    test_expiry_notice_hold(false, false);
    test_expiry_notice_hold(true, false);
    test_expiry_notice_hold(false, true);
    test_notice_dispatch_failure_is_not_unlock();
    test_disconnect_while_covered_is_not_unlock();
    test_notice_hotplug_waits_for_configure();
    test_unlock_protocol(0, false, 0, true);
    test_unlock_protocol(1, false, 0, true);
    test_unlock_protocol(2, false, 2, false);
    test_unlock_protocol(0, true, 2, false);
    test_unlock_fd_unlocks_without_password();
    test_unlock_fd_reports_before_authentication_ends();
    test_closed_unlock_fd_does_not_spin();
    test_rejected_lock();
    if (latch_failures != 0) {
        std::cerr << latch_failures << " checks failed\n";
        return 1;
    }
    return 0;
}
