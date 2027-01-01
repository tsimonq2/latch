// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Simon Quigley

#include "session.hpp"

#include "lock_state.hpp"
#include "scale.hpp"
#include "secret.hpp"

#include <wayland-client.h>

#include "ext-session-lock-v1-client-protocol.h"

#include <xkbcommon/xkbcommon-compose.h>
#include <xkbcommon/xkbcommon.h>

#include <fcntl.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace latch {
namespace {

struct Buffer {
    wl_buffer* buffer = nullptr;
    uint8_t* data = nullptr;
    std::size_t bytes = 0;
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
    bool configured = false;
    bool committed = false;
};

struct Client {
    SessionRequest request;
    LockMachine machine;
    wl_display* display = nullptr;
    wl_registry* registry = nullptr;
    wl_compositor* compositor = nullptr;
    wl_shm* shm = nullptr;
    wl_seat* seat = nullptr;
    uint32_t seat_name = 0;
    uint32_t seat_version = 0;
    std::vector<std::pair<uint32_t, uint32_t>> seats;
    wl_keyboard* keyboard = nullptr;
    ext_session_lock_manager_v1* manager = nullptr;
    ext_session_lock_v1* lock = nullptr;
    uint32_t lock_id = 0;
    xkb_context* xkb = nullptr;
    xkb_keymap* keymap = nullptr;
    struct xkb_state* key_state = nullptr;
    xkb_compose_table* compose_table = nullptr;
    xkb_compose_state* compose_state = nullptr;
    std::vector<Output> outputs;
    SecretBuffer password;
    bool failed = false;
    bool checking = false;
    bool caps_lock = false;
    std::string fail_message;
    std::string auth_message;
    wl_surface* focus = nullptr;
    bool ready_sent = false;
    bool ready_byte_sent = false;
    bool notice_unlock = false;
    bool notice_painted = false;
    bool notice_dismissed = false;
    std::chrono::steady_clock::time_point notice_deadline{};
    int frame_pending = 0;
    std::vector<wl_callback*> frame_callbacks;
    bool running = true;
    bool needs_unlock_sync = false;
    bool saw_finished = false;
    int code = 0;
    int auth_fd = -1;
    std::thread auth_thread;
    std::atomic<bool> auth_ok{false};
    std::atomic<bool> auth_done{false};
    bool ready_write_failed = false;

    explicit Client(SessionRequest request_in)
        : request(std::move(request_in))
        , machine(request.require_lock)
    {
    }

    Client(const Client&) = delete;
    Client& operator=(const Client&) = delete;

    ~Client()
    {
        if (auth_thread.joinable()) {
            auth_thread.join();
        }
        if (auth_fd >= 0) {
            close(auth_fd);
        }
        password.wipe();
        for (auto& output : outputs) {
            if (output.buffer.data != nullptr) {
                munmap(output.buffer.data, output.buffer.bytes);
                output.buffer.data = nullptr;
            }
        }
        if (compose_state != nullptr) {
            xkb_compose_state_unref(compose_state);
        }
        if (compose_table != nullptr) {
            xkb_compose_table_unref(compose_table);
        }
        if (key_state != nullptr) {
            xkb_state_unref(key_state);
        }
        if (keymap != nullptr) {
            xkb_keymap_unref(keymap);
        }
        if (xkb != nullptr) {
            xkb_context_unref(xkb);
        }
        release_wayland();
    }

    // wl_display_disconnect does not free every proxy on this libwayland.
    void release_wayland()
    {
        if (display == nullptr) {
            return;
        }
        for (auto& output : outputs) {
            if (output.buffer.data != nullptr) {
                munmap(output.buffer.data, output.buffer.bytes);
                output.buffer.data = nullptr;
            }
            if (output.buffer.buffer != nullptr) {
                wl_buffer_destroy(output.buffer.buffer);
                output.buffer.buffer = nullptr;
            }
            if (output.lock_surface != nullptr) {
                ext_session_lock_surface_v1_destroy(output.lock_surface);
                output.lock_surface = nullptr;
            }
            if (output.surface != nullptr) {
                wl_surface_destroy(output.surface);
                output.surface = nullptr;
            }
            if (output.output != nullptr) {
                wl_proxy_destroy(reinterpret_cast<wl_proxy*>(output.output));
                output.output = nullptr;
            }
        }
        if (keyboard != nullptr) {
            wl_proxy_destroy(reinterpret_cast<wl_proxy*>(keyboard));
            keyboard = nullptr;
        }
        if (seat != nullptr) {
            wl_proxy_destroy(reinterpret_cast<wl_proxy*>(seat));
            seat = nullptr;
        }
        if (lock != nullptr) {
            wl_proxy_destroy(reinterpret_cast<wl_proxy*>(lock));
            lock = nullptr;
        }
        if (manager != nullptr) {
            wl_proxy_destroy(reinterpret_cast<wl_proxy*>(manager));
            manager = nullptr;
        }
        if (shm != nullptr) {
            wl_proxy_destroy(reinterpret_cast<wl_proxy*>(shm));
            shm = nullptr;
        }
        if (compositor != nullptr) {
            wl_proxy_destroy(reinterpret_cast<wl_proxy*>(compositor));
            compositor = nullptr;
        }
        if (registry != nullptr) {
            wl_proxy_destroy(reinterpret_cast<wl_proxy*>(registry));
            registry = nullptr;
        }
        wl_display_disconnect(display);
        display = nullptr;
    }
};

void destroy_buffer(Buffer& buffer)
{
    if (buffer.buffer != nullptr) {
        wl_buffer_destroy(buffer.buffer);
    }
    if (buffer.data != nullptr) {
        munmap(buffer.data, buffer.bytes);
    }
    buffer = {};
}

int create_shm_fd(std::size_t size)
{
    const int fd = memfd_create("latch", MFD_CLOEXEC);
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
    const uint32_t surface_version = output.surface == nullptr
                                         ? 0
                                         : wl_proxy_get_version(reinterpret_cast<wl_proxy*>(output.surface));
    const int effective_scale = surface_version >= WL_SURFACE_SET_BUFFER_SCALE_SINCE_VERSION ? output.scale : 1;
    const auto plan = plan_scale(width, height, std::nullopt, effective_scale);
    if (!plan) {
        client.machine.commit(output.id, width, height, true);
        return false;
    }
    const int stride = plan->buffer_width * 4;
    const auto bytes = static_cast<std::size_t>(stride) * static_cast<std::size_t>(plan->buffer_height);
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
    paint.typed = client.password.codepoints();
    paint.failed = client.failed;
    paint.fail_message = client.fail_message;
    paint.checking = client.checking;
    paint.caps_lock = client.caps_lock;
    if (client.request.paint) {
        client.request.paint(paint, pixels, stride);
    } else {
        std::memset(pixels, 0x1a, bytes);
    }
    wl_shm_pool* pool = wl_shm_create_pool(client.shm, fd, static_cast<int32_t>(bytes));
    close(fd);
    if (pool == nullptr) {
        munmap(mapped, bytes);
        return false;
    }
    wl_buffer* created = wl_shm_pool_create_buffer(pool, 0, plan->buffer_width, plan->buffer_height, stride,
                                                   WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    if (created == nullptr) {
        munmap(mapped, bytes);
        return false;
    }
    destroy_buffer(output.buffer);
    output.buffer.buffer = created;
    output.buffer.data = pixels;
    output.buffer.bytes = bytes;
    output.buffer.stride = stride;
    output.buffer.height = plan->buffer_height;
    if (surface_version >= WL_SURFACE_SET_BUFFER_SCALE_SINCE_VERSION) {
        wl_surface_set_buffer_scale(output.surface, plan->buffer_scale);
    }
    wl_surface_attach(output.surface, output.buffer.buffer, 0, 0);
    if (surface_version >= WL_SURFACE_DAMAGE_BUFFER_SINCE_VERSION) {
        wl_surface_damage_buffer(output.surface, 0, 0, plan->buffer_width, plan->buffer_height);
    } else {
        wl_surface_damage(output.surface, 0, 0, width, height);
    }
    wl_surface_commit(output.surface);
    const bool committed = client.machine.commit(output.id, width, height, false);
    if (committed) {
        output.committed = true;
    }
    return committed;
}

void repaint(Client& client)
{
    for (auto& output : client.outputs) {
        if (output.surface != nullptr && output.width > 0 && output.height > 0) {
            commit_frame(client, output, output.width, output.height);
        }
    }
    if (client.display != nullptr) {
        wl_display_flush(client.display);
    }
}

bool write_all(int fd, const void* data, std::size_t size)
{
    const auto* bytes = static_cast<const unsigned char*>(data);
    std::size_t done = 0;
    while (done < size) {
        const ssize_t wrote = write(fd, bytes + done, size - done);
        if (wrote > 0) {
            done += static_cast<std::size_t>(wrote);
            continue;
        }
        if (wrote < 0 && errno == EINTR) {
            continue;
        }
        if (wrote < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            pollfd wait{};
            wait.fd = fd;
            wait.events = POLLOUT;
            const int ready = poll(&wait, 1, 1000);
            if (ready < 0 && errno == EINTR) {
                continue;
            }
            if (ready > 0) {
                continue;
            }
            errno = EAGAIN;
            return false;
        }
        return false;
    }
    return true;
}

bool read_all(int fd, void* data, std::size_t size)
{
    auto* bytes = static_cast<unsigned char*>(data);
    std::size_t done = 0;
    while (done < size) {
        const ssize_t got = read(fd, bytes + done, size - done);
        if (got > 0) {
            done += static_cast<std::size_t>(got);
            continue;
        }
        if (got < 0 && errno == EINTR) {
            continue;
        }
        return false;
    }
    return true;
}

void send_ready_byte(Client& client)
{
    if (client.ready_byte_sent || client.request.ready_fd < 0) {
        return;
    }
    const char byte = '\n';
    if (!write_all(client.request.ready_fd, &byte, 1)) {
        const int saved = errno;
        if (!client.ready_write_failed) {
            std::cerr << "latch: failed to write readiness: " << std::strerror(saved) << "\n";
            client.ready_write_failed = true;
        }
        if (saved == EAGAIN || saved == EWOULDBLOCK || saved == EINTR) {
            return;
        }
        client.ready_byte_sent = true;
        return;
    }
    client.ready_byte_sent = true;
    const int flags = fcntl(client.request.ready_fd, F_GETFD);
    if (flags >= 0) {
        (void)fcntl(client.request.ready_fd, F_SETFD, flags | FD_CLOEXEC);
    }
}

void maybe_ready(Client& client)
{
    if (!client.machine.secure()) {
        return;
    }
    if (!client.ready_sent) {
        client.ready_sent = true;
        if (client.request.on_ready) {
            client.request.on_ready();
        }
    }
    send_ready_byte(client);
}

void finish(Client& client, int code)
{
    client.code = code;
    client.running = false;
}

void destroy_lock_role(Output& output)
{
    destroy_buffer(output.buffer);
    if (output.lock_surface != nullptr) {
        ext_session_lock_surface_v1_destroy(output.lock_surface);
        output.lock_surface = nullptr;
    }
    if (output.surface != nullptr) {
        wl_surface_destroy(output.surface);
        output.surface = nullptr;
    }
    output.configured = false;
    output.committed = false;
    output.width = 0;
    output.height = 0;
}

void destroy_roles(Client& client)
{
    if (client.focus != nullptr) {
        client.focus = nullptr;
    }
    for (auto& output : client.outputs) {
        destroy_lock_role(output);
    }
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

Output* output_from_id(Client& client, uint32_t id)
{
    for (auto& slot : client.outputs) {
        if (slot.id == id) {
            return &slot;
        }
    }
    return nullptr;
}

void configure_surface(void* data, ext_session_lock_surface_v1* surface, uint32_t serial, uint32_t width,
                       uint32_t height)
{
    auto* client = static_cast<Client*>(data);
    if (width > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
        height > static_cast<uint32_t>(std::numeric_limits<int>::max())) {
        finish(*client, 2);
        return;
    }
    for (auto& output : client->outputs) {
        if (output.lock_surface != surface) {
            continue;
        }
        output.width = static_cast<int>(width);
        output.height = static_cast<int>(height);
        client->machine.configure(output.id, serial, output.width, output.height);
        if (!client->machine.ack(output.id, serial)) {
            finish(*client, 2);
            return;
        }
        ext_session_lock_surface_v1_ack_configure(surface, serial);
        output.configured = true;
        if (!commit_frame(*client, output, output.width, output.height)) {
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
    if (client.lock == nullptr || output.surface != nullptr) {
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
}

void unlock_now(Client& client);
void request_notice_unlock(Client& client);
void reset_compose(Client& client);

void begin_auth(Client& client)
{
    if (client.checking) {
        return;
    }
    client.checking = true;
    client.failed = false;
    client.fail_message.clear();
    client.auth_done.store(false, std::memory_order_relaxed);
    SecretBuffer secret = std::move(client.password);
    client.password.wipe();
    reset_compose(client);
    repaint(client);
    if (client.auth_fd < 0) {
        client.auth_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    }
    auto run_auth = [&client](std::string_view password) {
        AuthReply reply;
        if (client.request.authenticate) {
            reply = client.request.authenticate(password);
        }
        return reply;
    };
    if (client.auth_fd < 0) {
        const auto reply = run_auth(secret.view());
        client.checking = false;
        client.auth_ok.store(reply.ok);
        client.auth_message = reply.message;
        if (!reply.ok) {
            client.failed = true;
            client.fail_message = reply.message;
            repaint(client);
            return;
        }
        if (!reply.message.empty()) {
            client.failed = true;
            client.fail_message = reply.message;
            repaint(client);
            request_notice_unlock(client);
            return;
        }
        unlock_now(client);
        return;
    }
    if (client.auth_thread.joinable()) {
        client.auth_thread.join();
    }
    client.auth_thread = std::thread([&client, secret = std::move(secret)]() mutable {
        AuthReply reply;
        if (client.request.authenticate) {
            reply = client.request.authenticate(secret.view());
        }
        secret.wipe();
        client.auth_ok.store(reply.ok);
        client.auth_message = reply.message;
        bool notified = true;
        if (client.auth_fd >= 0 && !client.request.fail_auth_notify) {
            const uint64_t one = 1;
            notified = write_all(client.auth_fd, &one, sizeof one);
        } else if (client.request.fail_auth_notify) {
            notified = false;
        }
        if (!notified) {
            std::cerr << "latch: failed to notify authentication completion\n";
        }
        client.auth_done.store(true, std::memory_order_release);
    });
}

void on_frame_done(void* data, wl_callback* callback, uint32_t)
{
    auto* client = static_cast<Client*>(data);
    if (client->frame_pending > 0) {
        --client->frame_pending;
    }
    for (auto& slot : client->frame_callbacks) {
        if (slot == callback) {
            slot = nullptr;
        }
    }
    wl_callback_destroy(callback);
}

const wl_callback_listener kFrameListener{on_frame_done};

void drop_frame_callbacks(Client& client)
{
    for (wl_callback* callback : client.frame_callbacks) {
        if (callback != nullptr) {
            wl_callback_destroy(callback);
        }
    }
    client.frame_callbacks.clear();
    client.frame_pending = 0;
}

bool wait_for_present(Client& client)
{
    if (client.display == nullptr) {
        return false;
    }
    drop_frame_callbacks(client);
    for (auto& output : client.outputs) {
        if (output.surface == nullptr || !output.configured || !output.committed) {
            continue;
        }
        wl_callback* callback = wl_surface_frame(output.surface);
        if (callback == nullptr) {
            continue;
        }
        wl_callback_add_listener(callback, &kFrameListener, &client);
        client.frame_callbacks.push_back(callback);
        ++client.frame_pending;
        wl_surface_commit(output.surface);
    }
    if (client.frame_pending == 0) {
        drop_frame_callbacks(client);
        return true;
    }
    wl_display_flush(client.display);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
    while (client.frame_pending > 0 && client.running) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            break;
        }
        const auto remain = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        pollfd wait{};
        wait.fd = wl_display_get_fd(client.display);
        wait.events = POLLIN;
        const int ready = poll(&wait, 1, static_cast<int>(std::max<std::int64_t>(1, remain)));
        if (ready > 0 && (wait.revents & POLLIN) != 0) {
            if (wl_display_dispatch(client.display) < 0) {
                drop_frame_callbacks(client);
                return false;
            }
        } else if (ready == 0) {
            break;
        } else if (ready < 0 && errno != EINTR) {
            break;
        }
    }
    drop_frame_callbacks(client);
    return client.display != nullptr && wl_display_get_error(client.display) == 0;
}

void unlock_now(Client& client)
{
    if (!client.machine.request_unlock() || client.lock == nullptr) {
        client.failed = true;
        client.checking = false;
        repaint(client);
        return;
    }
    client.lock_id = wl_proxy_get_id(reinterpret_cast<wl_proxy*>(client.lock));
    ext_session_lock_v1_unlock_and_destroy(client.lock);
    client.lock = nullptr;
    destroy_roles(client);
    client.needs_unlock_sync = true;
    finish(client, 0);
}

void request_notice_unlock(Client& client)
{
    client.notice_unlock = true;
    client.notice_painted = false;
    client.notice_dismissed = false;
}

void finish_auth(Client& client)
{
    uint64_t value = 0;
    if (client.auth_fd >= 0) {
        if (!read_all(client.auth_fd, &value, sizeof value) &&
            errno != EAGAIN && errno != EWOULDBLOCK &&
            !client.auth_done.load(std::memory_order_acquire)) {
            client.auth_ok.store(false);
            client.auth_message = "authentication notification failed";
        }
    }
    if (client.auth_thread.joinable()) {
        client.auth_thread.join();
    }
    client.checking = false;
    client.auth_done.store(false, std::memory_order_relaxed);
    if (!client.auth_ok.load()) {
        client.failed = true;
        client.fail_message = client.auth_message;
        repaint(client);
        return;
    }
    if (!client.auth_message.empty()) {
        client.failed = true;
        client.fail_message = client.auth_message;
        repaint(client);
        request_notice_unlock(client);
        return;
    }
    unlock_now(client);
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
        if (client->machine.request_unlock() && client->lock != nullptr) {
            ext_session_lock_v1_unlock_and_destroy(lock);
            client->lock = nullptr;
        }
        destroy_roles(*client);
        client->saw_finished = true;
        client->needs_unlock_sync = true;
        finish(*client, 0);
        return;
    }
    if (client->machine.request_destroy() && client->lock != nullptr) {
        ext_session_lock_v1_destroy(lock);
        client->lock = nullptr;
    }
    finish(*client, client->machine.exit_code().value_or(0));
}

const ext_session_lock_v1_listener kLockListener{on_locked, on_finished};

bool control_held(const Client& client)
{
    return client.key_state != nullptr &&
           xkb_state_mod_name_is_active(client.key_state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) == 1;
}

class MappedUtf8 {
public:
    MappedUtf8() = default;
    MappedUtf8(const MappedUtf8&) = delete;
    MappedUtf8& operator=(const MappedUtf8&) = delete;
    ~MappedUtf8() { release(); }

    bool allocate(std::size_t bytes)
    {
        release();
        if (bytes == 0) {
            return false;
        }
        void* mapped = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (mapped == MAP_FAILED) {
            return false;
        }
        data_ = static_cast<char*>(mapped);
        bytes_ = bytes;
        (void)mlock(data_, bytes_);
        return true;
    }

    char* data() { return data_; }
    std::size_t bytes() const { return bytes_; }

    void release()
    {
        if (data_ == nullptr) {
            return;
        }
        explicit_bzero(data_, bytes_);
        (void)munlock(data_, bytes_);
        munmap(data_, bytes_);
        data_ = nullptr;
        bytes_ = 0;
    }

private:
    char* data_ = nullptr;
    std::size_t bytes_ = 0;
};

void append_utf8_from_key(Client& client, xkb_keycode_t key)
{
    if (client.key_state == nullptr) {
        return;
    }
    const int needed = xkb_state_key_get_utf8(client.key_state, key, nullptr, 0);
    if (needed <= 0) {
        return;
    }
    MappedUtf8 text;
    if (!text.allocate(static_cast<std::size_t>(needed) + 1)) {
        return;
    }
    const int wrote = xkb_state_key_get_utf8(client.key_state, key, text.data(), text.bytes());
    if (wrote <= 0 || wrote > needed) {
        return;
    }
    if (wrote == 1 && (static_cast<unsigned char>(text.data()[0]) < 0x20 ||
                       static_cast<unsigned char>(text.data()[0]) == 0x7f)) {
        return;
    }
    client.password.append_utf8(std::string_view(text.data(), static_cast<std::size_t>(wrote)));
}

void append_key_utf8(Client& client, uint32_t key)
{
    append_utf8_from_key(client, key);
}

const char* compose_locale()
{
    const char* locale = std::getenv("LC_ALL");
    if (locale == nullptr || locale[0] == '\0') {
        locale = std::getenv("LC_CTYPE");
    }
    if (locale == nullptr || locale[0] == '\0') {
        locale = std::getenv("LANG");
    }
    if (locale == nullptr || locale[0] == '\0') {
        locale = "C.UTF-8";
    }
    return locale;
}

void init_compose(Client& client)
{
    if (client.xkb == nullptr) {
        return;
    }
    const char* locale = compose_locale();
    client.compose_table = xkb_compose_table_new_from_locale(client.xkb, locale, XKB_COMPOSE_COMPILE_NO_FLAGS);
    if (client.compose_table == nullptr && std::strcmp(locale, "C.UTF-8") != 0) {
        client.compose_table =
            xkb_compose_table_new_from_locale(client.xkb, "C.UTF-8", XKB_COMPOSE_COMPILE_NO_FLAGS);
    }
    if (client.compose_table != nullptr) {
        client.compose_state = xkb_compose_state_new(client.compose_table, XKB_COMPOSE_STATE_NO_FLAGS);
    }
}

void reset_compose(Client& client)
{
    if (client.compose_state != nullptr) {
        xkb_compose_state_reset(client.compose_state);
    }
}

bool append_composed_utf8(Client& client)
{
    const int needed = xkb_compose_state_get_utf8(client.compose_state, nullptr, 0);
    if (needed <= 0) {
        return false;
    }
    MappedUtf8 text;
    if (!text.allocate(static_cast<std::size_t>(needed) + 1)) {
        return false;
    }
    const int wrote = xkb_compose_state_get_utf8(client.compose_state, text.data(), text.bytes());
    if (wrote <= 0 || wrote > needed) {
        return false;
    }
    client.password.append_utf8(std::string_view(text.data(), static_cast<std::size_t>(wrote)));
    return true;
}

void on_keymap(void* data, wl_keyboard*, uint32_t format, int32_t fd, uint32_t size)
{
    auto* client = static_cast<Client*>(data);
    if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 || client->xkb == nullptr || size == 0) {
        close(fd);
        return;
    }
    void* mapped = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (mapped == MAP_FAILED) {
        return;
    }
    const auto* text = static_cast<const char*>(mapped);
    const std::size_t length = text[size - 1] == '\0' ? size - 1 : size;
    xkb_keymap* keymap = xkb_keymap_new_from_buffer(client->xkb, text, length, XKB_KEYMAP_FORMAT_TEXT_V1,
                                                    XKB_KEYMAP_COMPILE_NO_FLAGS);
    munmap(mapped, size);
    if (keymap == nullptr) {
        return;
    }
    if (client->key_state != nullptr) {
        xkb_state_unref(client->key_state);
        client->key_state = nullptr;
    }
    if (client->keymap != nullptr) {
        xkb_keymap_unref(client->keymap);
    }
    client->keymap = keymap;
    client->key_state = xkb_state_new(client->keymap);
    reset_compose(*client);
}

void on_enter(void* data, wl_keyboard*, uint32_t, wl_surface* surface, wl_array*)
{
    auto* client = static_cast<Client*>(data);
    client->focus = surface;
    repaint(*client);
}
void on_leave(void* data, wl_keyboard*, uint32_t, wl_surface*)
{
    auto* client = static_cast<Client*>(data);
    client->focus = nullptr;
    client->caps_lock = false;
    reset_compose(*client);
    if (client->keymap != nullptr) {
        if (client->key_state != nullptr) {
            xkb_state_unref(client->key_state);
        }
        client->key_state = xkb_state_new(client->keymap);
    }
    repaint(*client);
}

void on_key(void* data, wl_keyboard*, uint32_t, uint32_t, uint32_t key, uint32_t state)
{
    auto* client = static_cast<Client*>(data);
    if (client->notice_unlock) {
        if (state == WL_KEYBOARD_KEY_STATE_PRESSED) {
            client->notice_dismissed = true;
        }
        return;
    }
    if (state != WL_KEYBOARD_KEY_STATE_PRESSED || client->key_state == nullptr || !client->machine.saw_locked() ||
        client->checking) {
        return;
    }
    const xkb_keysym_t sym = xkb_state_key_get_one_sym(client->key_state, key + 8);
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
        begin_auth(*client);
        return;
    }
    client->failed = false;
    if (sym == XKB_KEY_Escape || (sym == XKB_KEY_u && control_held(*client))) {
        reset_compose(*client);
        client->password.wipe();
        repaint(*client);
        return;
    }
    if (sym == XKB_KEY_BackSpace) {
        reset_compose(*client);
        client->password.pop_codepoint();
        repaint(*client);
        return;
    }
    if (client->compose_state != nullptr &&
        xkb_compose_state_feed(client->compose_state, sym) == XKB_COMPOSE_FEED_ACCEPTED) {
        const xkb_compose_status status = xkb_compose_state_get_status(client->compose_state);
        if (status == XKB_COMPOSE_COMPOSING) {
            return;
        }
        if (status == XKB_COMPOSE_CANCELLED) {
            reset_compose(*client);
            repaint(*client);
            return;
        }
        if (status == XKB_COMPOSE_COMPOSED) {
            append_composed_utf8(*client);
            reset_compose(*client);
            repaint(*client);
            return;
        }
    }
    append_key_utf8(*client, key + 8);
    repaint(*client);
}

void on_modifiers(void* data, wl_keyboard*, uint32_t, uint32_t depressed, uint32_t latched, uint32_t locked,
                  uint32_t group)
{
    auto* client = static_cast<Client*>(data);
    if (client->key_state != nullptr) {
        xkb_state_update_mask(client->key_state, depressed, latched, locked, 0, 0, group);
        client->caps_lock = xkb_state_led_name_is_active(client->key_state, XKB_LED_NAME_CAPS) == 1;
    }
    repaint(*client);
}
void on_repeat(void*, wl_keyboard*, int32_t, int32_t) {}

const wl_keyboard_listener kKeyboardListener{on_keymap, on_enter, on_leave, on_key, on_modifiers, on_repeat};

void release_keyboard(Client& client)
{
    if (client.keyboard == nullptr) {
        return;
    }
    if (wl_proxy_get_version(reinterpret_cast<wl_proxy*>(client.keyboard)) >= WL_KEYBOARD_RELEASE_SINCE_VERSION) {
        wl_keyboard_release(client.keyboard);
    } else {
        wl_keyboard_destroy(client.keyboard);
    }
    client.keyboard = nullptr;
}

void seat_caps(void* data, wl_seat* seat, uint32_t capabilities)
{
    auto* client = static_cast<Client*>(data);
    if ((capabilities & WL_SEAT_CAPABILITY_KEYBOARD) == 0) {
        release_keyboard(*client);
        client->focus = nullptr;
        client->caps_lock = false;
        reset_compose(*client);
        if (client->keymap != nullptr) {
            if (client->key_state != nullptr) {
                xkb_state_unref(client->key_state);
            }
            client->key_state = xkb_state_new(client->keymap);
        }
        return;
    }
    if (client->keyboard == nullptr) {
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
void output_done(void* data, wl_output* output)
{
    auto* client = static_cast<Client*>(data);
    if (auto* slot = output_from_wl(*client, output); slot != nullptr && slot->surface != nullptr && slot->width > 0 &&
                                                       slot->height > 0) {
        commit_frame(*client, *slot, slot->width, slot->height);
    }
}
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
        slot->name = name == nullptr ? "" : name;
    }
}
void output_description(void*, wl_output*, const char*) {}
const wl_output_listener kOutputListener{output_geometry, output_mode, output_done, output_scale, output_name,
                                         output_description};

void bind_seat(Client& client, uint32_t name, uint32_t version);

void on_global(void* data, wl_registry* registry, uint32_t name, const char* interface, uint32_t version)
{
    auto* client = static_cast<Client*>(data);
    if (std::strcmp(interface, wl_compositor_interface.name) == 0 && client->compositor == nullptr) {
        client->compositor = static_cast<wl_compositor*>(
            wl_registry_bind(registry, name, &wl_compositor_interface, std::min(version, 6u)));
    } else if (std::strcmp(interface, wl_shm_interface.name) == 0 && client->shm == nullptr) {
        client->shm = static_cast<wl_shm*>(wl_registry_bind(registry, name, &wl_shm_interface, 1));
    } else if (std::strcmp(interface, wl_seat_interface.name) == 0) {
        client->seats.emplace_back(name, version);
        if (client->seat == nullptr) {
            bind_seat(*client, name, version);
        }
    } else if (std::strcmp(interface, wl_output_interface.name) == 0) {
        Output output;
        output.id = name;
        output.output = static_cast<wl_output*>(
            wl_registry_bind(registry, name, &wl_output_interface, std::min(version, 4u)));
        client->outputs.push_back(std::move(output));
        wl_output_add_listener(client->outputs.back().output, &kOutputListener, client);
        if (client->lock != nullptr) {
            make_lock_surface(*client, client->outputs.back());
            wl_display_flush(client->display);
        }
    } else if (std::strcmp(interface, ext_session_lock_manager_v1_interface.name) == 0 && client->manager == nullptr) {
        client->manager = static_cast<ext_session_lock_manager_v1*>(
            wl_registry_bind(registry, name, &ext_session_lock_manager_v1_interface, 1));
    }
}

void bind_seat(Client& client, uint32_t name, uint32_t version)
{
    if (client.registry == nullptr || client.seat != nullptr) {
        return;
    }
    client.seat = static_cast<wl_seat*>(
        wl_registry_bind(client.registry, name, &wl_seat_interface, std::min(version, 5u)));
    client.seat_name = name;
    client.seat_version = version;
    wl_seat_add_listener(client.seat, &kSeatListener, &client);
}

void drop_seat(Client& client)
{
    release_keyboard(client);
    client.focus = nullptr;
    client.caps_lock = false;
    reset_compose(client);
    if (client.key_state != nullptr) {
        xkb_state_unref(client.key_state);
        client.key_state = nullptr;
    }
    if (client.keymap != nullptr) {
        xkb_keymap_unref(client.keymap);
        client.keymap = nullptr;
    }
    if (client.seat != nullptr) {
        if (wl_proxy_get_version(reinterpret_cast<wl_proxy*>(client.seat)) >= WL_SEAT_RELEASE_SINCE_VERSION) {
            wl_seat_release(client.seat);
        } else {
            wl_seat_destroy(client.seat);
        }
        client.seat = nullptr;
    }
    client.seat_name = 0;
    client.seat_version = 0;
}

void on_global_remove(void* data, wl_registry*, uint32_t name)
{
    auto* client = static_cast<Client*>(data);
    const auto seat = std::find_if(client->seats.begin(), client->seats.end(),
                                   [name](const auto& item) { return item.first == name; });
    if (seat != client->seats.end()) {
        client->seats.erase(seat);
        if (client->seat_name == name) {
            drop_seat(*client);
            if (!client->seats.empty()) {
                bind_seat(*client, client->seats.front().first, client->seats.front().second);
            }
        }
        return;
    }
    auto* slot = output_from_id(*client, name);
    if (slot == nullptr) {
        return;
    }
    if (client->focus == slot->surface) {
        client->focus = nullptr;
    }
    destroy_lock_role(*slot);
    if (slot->output != nullptr) {
        if (wl_proxy_get_version(reinterpret_cast<wl_proxy*>(slot->output)) >= WL_OUTPUT_RELEASE_SINCE_VERSION) {
            wl_output_release(slot->output);
        } else {
            wl_output_destroy(slot->output);
        }
        slot->output = nullptr;
    }
    client->machine.output_removed(name);
    const auto id = name;
    std::erase_if(client->outputs, [id](const Output& output) { return output.id == id; });
    maybe_ready(*client);
    repaint(*client);
}

const wl_registry_listener kRegistryListener{on_global, on_global_remove};

bool unlock_protocol_accepted(Client& client)
{
    if (!client.machine.unlock_was_sent() || client.display == nullptr) {
        return false;
    }
    if (wl_display_get_error(client.display) != EPROTO) {
        return false;
    }
    const wl_interface* interface = nullptr;
    uint32_t id = 0;
    const uint32_t code = wl_display_get_protocol_error(client.display, &interface, &id);
    // unlock_and_destroy is a destructor, so libwayland may report a null
    // interface and id 0 after the proxy is already gone. The saved id still
    // identifies the lock object that was destroyed for this unlock.
    const bool lock_object = id == client.lock_id || id == 0;
    const bool lock_interface = interface == nullptr || interface == &ext_session_lock_v1_interface;
    return code == 1 && lock_object && lock_interface && client.lock_id != 0;
}

void sync_unlock(Client& client)
{
    if (!client.needs_unlock_sync || client.display == nullptr) {
        return;
    }
    const int synced = wl_display_roundtrip(client.display);
    if (synced < 0 && !client.saw_finished) {
        if (unlock_protocol_accepted(client)) {
            client.machine.unlock_already_gone();
            client.code = 0;
        } else {
            client.code = 2;
        }
    }
    if (client.code == 0 && client.request.on_unlock) {
        client.request.on_unlock();
    }
}

} // namespace

int run_session(const SessionRequest& request)
{
    Client client(request);
    client.xkb = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    init_compose(client);
    client.display = wl_display_connect(nullptr);
    if (client.display == nullptr) {
        return 5;
    }
    client.registry = wl_display_get_registry(client.display);
    wl_registry_add_listener(client.registry, &kRegistryListener, &client);
    if (wl_display_roundtrip(client.display) < 0 || wl_display_roundtrip(client.display) < 0) {
        return 2;
    }
    client.machine.note_outputs_known();
    if (client.manager == nullptr || client.compositor == nullptr || client.shm == nullptr) {
        client.machine.missing_global();
        return 3;
    }
    client.lock = ext_session_lock_manager_v1_lock(client.manager);
    client.lock_id = wl_proxy_get_id(reinterpret_cast<wl_proxy*>(client.lock));
    ext_session_lock_v1_add_listener(client.lock, &kLockListener, &client);
    for (auto& output : client.outputs) {
        make_lock_surface(client, output);
    }
    while (client.running) {
        while (client.running && wl_display_prepare_read(client.display) != 0) {
            if (wl_display_dispatch_pending(client.display) < 0) {
                // Only a real unlock may leave exit 0.
                client.code = unlock_protocol_accepted(client) ? 0 : 2;
                client.running = false;
            }
        }
        if (!client.running) {
            break;
        }
        wl_display_flush(client.display);
        pollfd fds[3] = {};
        fds[0].fd = wl_display_get_fd(client.display);
        fds[0].events = POLLIN;
        nfds_t count = 1;
        if (client.checking && client.auth_fd >= 0) {
            fds[count].fd = client.auth_fd;
            fds[count].events = POLLIN;
            ++count;
        }
        const nfds_t unlock_slot = count;
        if (client.request.unlock_fd >= 0) {
            fds[count].fd = client.request.unlock_fd;
            fds[count].events = POLLIN;
            ++count;
        }
        const int waited = poll(fds, count, client.notice_unlock ? 50 : 1000);
        if (waited > 0 && (fds[0].revents & POLLIN) != 0) {
            wl_display_read_events(client.display);
        } else {
            wl_display_cancel_read(client.display);
        }
        if (wl_display_dispatch_pending(client.display) < 0 && client.running) {
            if (unlock_protocol_accepted(client)) {
                client.machine.unlock_already_gone();
                client.code = 0;
            } else {
                client.code = 2;
            }
            client.running = false;
        }
        if (client.running && client.request.unlock_fd >= 0 && waited > 0 &&
            (fds[unlock_slot].revents & (POLLIN | POLLHUP)) != 0) {
            char byte = 0;
            const ssize_t got = read(client.request.unlock_fd, &byte, 1);
            if (got == 1) {
                unlock_now(client);
            } else if (got == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
                // The daemon is gone. A closed pipe stays readable, so polling
                // it again would spin. The password still unlocks.
                client.request.unlock_fd = -1;
            }
        }
        if (client.running && client.checking &&
            (client.auth_done.load(std::memory_order_acquire) ||
             (waited > 0 && client.auth_fd >= 0 && (fds[1].revents & POLLIN) != 0 && fds[1].fd == client.auth_fd))) {
            finish_auth(client);
        } else if (client.running && waited == 0) {
            repaint(client);
        }
        if (client.running && client.ready_sent) {
            send_ready_byte(client);
        }
        if (client.running && client.notice_unlock) {
            if (!client.notice_painted) {
                if (!wait_for_present(client)) {
                    if (unlock_protocol_accepted(client)) {
                        client.machine.unlock_already_gone();
                        client.code = 0;
                    } else {
                        client.code = 2;
                    }
                    client.running = false;
                    break;
                }
                client.notice_painted = true;
                client.notice_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            }
            if (client.notice_dismissed || std::chrono::steady_clock::now() >= client.notice_deadline) {
                client.notice_unlock = false;
                unlock_now(client);
            }
        }
    }
    sync_unlock(client);
    if (!client.running) {
        return client.code;
    }
    return client.machine.exit_code().value_or(client.code);
}

} // namespace latch
