#include "session.hpp"

#include "lock_state.hpp"
#include "scale.hpp"
#include "secret.hpp"

#include <wayland-client.h>

#include "ext-session-lock-v1-client-protocol.h"
#include "fractional-scale-v1-client-protocol.h"
#include "viewporter-client-protocol.h"

#include <xkbcommon/xkbcommon-compose.h>
#include <xkbcommon/xkbcommon.h>

#include <fcntl.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace latch {
namespace {

bool write_all_best_effort(int fd, const void* data, std::size_t size)
{
    const auto* bytes = static_cast<const char*>(data);
    std::size_t offset = 0;
    while (offset < size) {
        const ssize_t n = write(fd, bytes + offset, size - offset);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        offset += static_cast<std::size_t>(n);
    }
    return true;
}

ssize_t read_once_eintr(int fd, void* data, std::size_t size)
{
    while (true) {
        const ssize_t n = read(fd, data, size);
        if (n < 0 && errno == EINTR) {
            continue;
        }
        return n;
    }
}

struct Buffer {
    wl_buffer* buffer = nullptr;
    uint8_t* data = nullptr;
    std::size_t bytes = 0;
    int width = 0;
    int height = 0;
    int stride = 0;
    bool busy = false;
};

struct Client;

struct Output {
    Client* client = nullptr;
    uint32_t id = 0;
    wl_output* output = nullptr;
    std::string name;
    int scale = 1;
    int preferred_scale = 0;
    std::optional<uint32_t> fractional_120ths;
    wl_surface* surface = nullptr;
    ext_session_lock_surface_v1* lock_surface = nullptr;
    wp_fractional_scale_v1* fractional_scale = nullptr;
    wp_viewport* viewport = nullptr;
    Buffer buffers[3]{};
    int next_buffer = 0;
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
    wp_fractional_scale_manager_v1* fractional_manager = nullptr;
    wp_viewporter* viewporter = nullptr;
    xkb_context* xkb = nullptr;
    xkb_keymap* keymap = nullptr;
    struct xkb_state* key_state = nullptr;
    xkb_compose_table* compose_table = nullptr;
    xkb_compose_state* compose_state = nullptr;
    std::vector<std::unique_ptr<Output>> outputs;
    SecretBuffer password;
    bool failed = false;
    std::string fail_message;
    bool checking = false;
    bool caps_lock = false;
    wl_surface* focus = nullptr;
    bool ready_sent = false;
    bool running = true;
    bool needs_unlock_sync = false;
    bool saw_finished = false;
    int code = 0;
    int auth_fd = -1;
    int repeat_fd = -1;
    int32_t repeat_rate = 25;
    int32_t repeat_delay = 600;
    uint32_t repeat_key = 0;
    bool repeating = false;
    bool unlock_fd_active = false;
    bool needs_repaint = false;
    std::string last_clock_key;
    std::thread auth_thread;
    std::atomic<bool> auth_ok{false};
    std::mutex auth_mutex;
    std::string auth_detail;

    explicit Client(SessionRequest request_in)
        : request(std::move(request_in))
        , machine(request.require_lock)
        , unlock_fd_active(request.unlock_fd >= 0)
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
        if (repeat_fd >= 0) {
            close(repeat_fd);
        }
        password.wipe();
        release_wayland();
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
    }

    // wl_display_disconnect does not free every proxy on this libwayland.
    void release_wayland()
    {
        if (display == nullptr) {
            return;
        }
        for (auto& ptr : outputs) {
            auto& output = *ptr;
            for (auto& buffer : output.buffers) {
                if (buffer.buffer != nullptr) {
                    wl_buffer_destroy(buffer.buffer);
                    buffer.buffer = nullptr;
                }
                if (buffer.data != nullptr) {
                    munmap(buffer.data, buffer.bytes);
                    buffer.data = nullptr;
                }
            }
            if (output.fractional_scale != nullptr) {
                wp_fractional_scale_v1_destroy(output.fractional_scale);
                output.fractional_scale = nullptr;
            }
            if (output.viewport != nullptr) {
                wp_viewport_destroy(output.viewport);
                output.viewport = nullptr;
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
        if (fractional_manager != nullptr) {
            wp_fractional_scale_manager_v1_destroy(fractional_manager);
            fractional_manager = nullptr;
        }
        if (viewporter != nullptr) {
            wp_viewporter_destroy(viewporter);
            viewporter = nullptr;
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

void on_buffer_release(void* data, wl_buffer*)
{
    auto* slot = static_cast<Buffer*>(data);
    slot->busy = false;
}

const wl_buffer_listener kBufferListener{on_buffer_release};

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

Buffer* acquire_buffer(Client& client, Output& output, int width, int height, int stride, std::size_t bytes)
{
    constexpr int kSlots = 3;
    for (int i = 0; i < kSlots; ++i) {
        const int idx = (output.next_buffer + i) % kSlots;
        Buffer& slot = output.buffers[idx];
        if (!slot.busy && slot.buffer != nullptr && slot.data != nullptr && slot.width == width &&
            slot.height == height && slot.stride == stride && slot.bytes == bytes) {
            output.next_buffer = (idx + 1) % kSlots;
            return &slot;
        }
    }
    int target = output.next_buffer;
    for (int i = 0; i < kSlots; ++i) {
        const int idx = (output.next_buffer + i) % kSlots;
        if (!output.buffers[idx].busy) {
            target = idx;
            break;
        }
    }
    Buffer& slot = output.buffers[target];
    const int fd = create_shm_fd(bytes);
    if (fd < 0) {
        return nullptr;
    }
    void* mapped = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (mapped == MAP_FAILED) {
        close(fd);
        return nullptr;
    }
    wl_shm_pool* pool = wl_shm_create_pool(client.shm, fd, static_cast<int32_t>(bytes));
    close(fd);
    if (pool == nullptr) {
        munmap(mapped, bytes);
        return nullptr;
    }
    wl_buffer* created = wl_shm_pool_create_buffer(pool, 0, width, height, stride, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    if (created == nullptr) {
        munmap(mapped, bytes);
        return nullptr;
    }
    destroy_buffer(slot);
    slot.buffer = created;
    slot.data = static_cast<uint8_t*>(mapped);
    slot.bytes = bytes;
    slot.width = width;
    slot.height = height;
    slot.stride = stride;
    slot.busy = false;
    wl_buffer_add_listener(slot.buffer, &kBufferListener, &slot);
    output.next_buffer = (target + 1) % kSlots;
    return &slot;
}

bool commit_frame(Client& client, Output& output, int width, int height)
{
    const uint32_t surface_version = output.surface == nullptr
                                         ? 0
                                         : wl_proxy_get_version(reinterpret_cast<wl_proxy*>(output.surface));
    const int base_scale = output.preferred_scale > 0 ? output.preferred_scale : output.scale;
    const int effective_scale = surface_version >= WL_SURFACE_SET_BUFFER_SCALE_SINCE_VERSION ? base_scale : 1;
    const std::optional<uint32_t> fractional =
        (output.viewport != nullptr && output.fractional_120ths.has_value()) ? output.fractional_120ths : std::nullopt;
    const auto plan = plan_scale(width, height, fractional, effective_scale);
    if (!plan) {
        client.machine.commit(output.id, width, height, true);
        return false;
    }
    const int stride = plan->buffer_width * 4;
    const auto bytes = static_cast<std::size_t>(stride) * static_cast<std::size_t>(plan->buffer_height);
    Buffer* slot = acquire_buffer(client, output, plan->buffer_width, plan->buffer_height, stride, bytes);
    if (slot == nullptr) {
        return false;
    }
    PaintRequest paint;
    paint.output_name = output.name.empty() ? std::to_string(output.id) : output.name;
    paint.width = plan->buffer_width;
    paint.height = plan->buffer_height;
    paint.logical_width = width;
    paint.logical_height = height;
    const bool any_focus = client.focus != nullptr;
    paint.focused = any_focus ? output.surface == client.focus : &output == client.outputs.front().get();
    paint.show_field = paint.focused;
    paint.typed = client.password.codepoints();
    paint.failed = client.failed;
    paint.fail_message = client.fail_message;
    paint.checking = client.checking;
    paint.caps_lock = client.caps_lock;
    if (client.request.paint) {
        client.request.paint(paint, slot->data, stride);
    } else {
        std::memset(slot->data, 0x1a, bytes);
    }
    slot->busy = true;
    if (plan->fractional && output.viewport != nullptr) {
        if (surface_version >= WL_SURFACE_SET_BUFFER_SCALE_SINCE_VERSION) {
            wl_surface_set_buffer_scale(output.surface, 1);
        }
        wp_viewport_set_destination(output.viewport, plan->destination_width, plan->destination_height);
    } else {
        if (output.viewport != nullptr) {
            wp_viewport_set_destination(output.viewport, -1, -1);
        }
        if (surface_version >= WL_SURFACE_SET_BUFFER_SCALE_SINCE_VERSION) {
            wl_surface_set_buffer_scale(output.surface, plan->buffer_scale);
        }
    }
    wl_surface_attach(output.surface, slot->buffer, 0, 0);
    if (surface_version >= WL_SURFACE_DAMAGE_BUFFER_SINCE_VERSION) {
        wl_surface_damage_buffer(output.surface, 0, 0, plan->buffer_width, plan->buffer_height);
    } else {
        wl_surface_damage(output.surface, 0, 0, width, height);
    }
    wl_surface_commit(output.surface);
    return client.machine.commit(output.id, width, height, false);
}

void repaint(Client& client)
{
    client.needs_repaint = false;
    if (client.request.clock_tick_key) {
        client.last_clock_key = client.request.clock_tick_key();
    }
    for (auto& ptr : client.outputs) {
        auto& output = *ptr;
        if (output.surface != nullptr && output.width > 0 && output.height > 0) {
            commit_frame(client, output, output.width, output.height);
        }
    }
    if (client.display != nullptr) {
        (void)wl_display_flush(client.display);
    }
}

void schedule_repaint(Client& client)
{
    client.needs_repaint = true;
}

void maybe_ready(Client& client)
{
    if (client.ready_sent || !client.machine.secure()) {
        return;
    }
    client.ready_sent = true;
    if (client.request.ready_fd >= 0) {
        const char byte = '\n';
        (void)write_all_best_effort(client.request.ready_fd, &byte, 1);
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

void stop_repeat(Client& client)
{
    client.repeating = false;
    if (client.repeat_fd >= 0) {
        itimerspec zero{};
        (void)timerfd_settime(client.repeat_fd, 0, &zero, nullptr);
    }
}

void start_repeat(Client& client, uint32_t key)
{
    if (client.repeat_rate <= 0 || client.repeat_delay < 0 || client.keymap == nullptr) {
        return;
    }
    if (xkb_keymap_key_repeats(client.keymap, key + 8) != 1) {
        return;
    }
    if (client.repeat_fd < 0) {
        client.repeat_fd = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK);
        if (client.repeat_fd < 0) {
            return;
        }
    }
    const long delay_ms = std::max<long>(1, client.repeat_delay);
    const long interval_ns = std::max<long>(1'000'000L, 1'000'000'000L / client.repeat_rate);
    itimerspec spec{};
    spec.it_value.tv_sec = delay_ms / 1000;
    spec.it_value.tv_nsec = (delay_ms % 1000) * 1'000'000L;
    spec.it_interval.tv_sec = interval_ns / 1'000'000'000L;
    spec.it_interval.tv_nsec = interval_ns % 1'000'000'000L;
    if (timerfd_settime(client.repeat_fd, 0, &spec, nullptr) == 0) {
        client.repeat_key = key;
        client.repeating = true;
    }
}

void destroy_lock_role(Output& output)
{
    for (auto& buffer : output.buffers) {
        destroy_buffer(buffer);
    }
    if (output.fractional_scale != nullptr) {
        wp_fractional_scale_v1_destroy(output.fractional_scale);
        output.fractional_scale = nullptr;
    }
    if (output.viewport != nullptr) {
        wp_viewport_destroy(output.viewport);
        output.viewport = nullptr;
    }
    if (output.lock_surface != nullptr) {
        ext_session_lock_surface_v1_destroy(output.lock_surface);
        output.lock_surface = nullptr;
    }
    if (output.surface != nullptr) {
        wl_surface_destroy(output.surface);
        output.surface = nullptr;
    }
}

void destroy_roles(Client& client)
{
    client.focus = nullptr;
    for (auto& output : client.outputs) {
        destroy_lock_role(*output);
    }
}

Output* output_from_wl(Client& client, wl_output* output)
{
    for (auto& slot : client.outputs) {
        if (slot->output == output) {
            return slot.get();
        }
    }
    return nullptr;
}

Output* output_from_id(Client& client, uint32_t id)
{
    for (auto& slot : client.outputs) {
        if (slot->id == id) {
            return slot.get();
        }
    }
    return nullptr;
}

void on_surface_enter(void*, wl_surface*, wl_output*) {}
void on_surface_leave(void*, wl_surface*, wl_output*) {}
void on_surface_preferred_scale(void* data, wl_surface*, int32_t factor)
{
    auto* output = static_cast<Output*>(data);
    const int next = std::max(factor, 1);
    if (output->preferred_scale == next) {
        return;
    }
    output->preferred_scale = next;
    if (output->client != nullptr && output->surface != nullptr && output->width > 0 && output->height > 0 &&
        output->viewport == nullptr) {
        commit_frame(*output->client, *output, output->width, output->height);
        (void)wl_display_flush(output->client->display);
    }
}
void on_surface_preferred_transform(void*, wl_surface*, uint32_t) {}

const wl_surface_listener kWlSurfaceListener{
    on_surface_enter,
    on_surface_leave,
    on_surface_preferred_scale,
    on_surface_preferred_transform,
};

void on_fractional_scale(void* data, wp_fractional_scale_v1*, uint32_t scale)
{
    auto* output = static_cast<Output*>(data);
    if (scale == 0 || output->fractional_120ths == scale) {
        return;
    }
    output->fractional_120ths = scale;
    if (output->client != nullptr && output->surface != nullptr && output->width > 0 && output->height > 0) {
        commit_frame(*output->client, *output, output->width, output->height);
        (void)wl_display_flush(output->client->display);
    }
}

const wp_fractional_scale_v1_listener kFractionalScaleListener{on_fractional_scale};

void configure_surface(void* data, ext_session_lock_surface_v1* surface, uint32_t serial, uint32_t width,
                       uint32_t height)
{
    auto* client = static_cast<Client*>(data);
    if (width > static_cast<uint32_t>(std::numeric_limits<int>::max()) ||
        height > static_cast<uint32_t>(std::numeric_limits<int>::max())) {
        finish(*client, 2);
        return;
    }
    for (auto& ptr : client->outputs) {
        auto& output = *ptr;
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
    wl_surface_add_listener(output.surface, &kWlSurfaceListener, &output);
    if (client.fractional_manager != nullptr && client.viewporter != nullptr) {
        output.viewport = wp_viewporter_get_viewport(client.viewporter, output.surface);
        output.fractional_scale =
            wp_fractional_scale_manager_v1_get_fractional_scale(client.fractional_manager, output.surface);
        wp_fractional_scale_v1_add_listener(output.fractional_scale, &kFractionalScaleListener, &output);
    }
    output.lock_surface = ext_session_lock_v1_get_lock_surface(client.lock, output.surface, output.output);
    ext_session_lock_surface_v1_add_listener(output.lock_surface, &kSurfaceListener, &client);
}

void unlock_now(Client& client);

bool run_auth_callback(const SessionRequest& request, std::string_view password, std::string& detail)
{
    detail.clear();
    if (request.authenticate_detailed) {
        return request.authenticate_detailed(password, detail);
    }
    if (request.authenticate) {
        return request.authenticate(password);
    }
    return false;
}

void begin_auth(Client& client)
{
    if (client.checking) {
        return;
    }
    stop_repeat(client);
    if (client.compose_state != nullptr) {
        xkb_compose_state_reset(client.compose_state);
    }
    client.checking = true;
    client.failed = false;
    client.fail_message.clear();
    SecretBuffer secret = std::move(client.password);
    client.password.wipe();
    repaint(client);
    if (client.auth_fd < 0) {
        client.auth_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    }
    if (client.auth_fd < 0) {
        std::string detail;
        const bool ok = run_auth_callback(client.request, secret.view(), detail);
        secret.wipe();
        client.checking = false;
        client.auth_ok.store(ok);
        if (!ok) {
            client.failed = true;
            client.fail_message = std::move(detail);
            repaint(client);
            return;
        }
        unlock_now(client);
        return;
    }
    if (client.auth_thread.joinable()) {
        client.auth_thread.join();
    }
    client.auth_thread = std::thread([&client, secret = std::move(secret)]() mutable {
        std::string detail;
        const bool ok = run_auth_callback(client.request, secret.view(), detail);
        secret.wipe();
        {
            std::lock_guard lock(client.auth_mutex);
            client.auth_detail = std::move(detail);
        }
        client.auth_ok.store(ok);
        const uint64_t one = 1;
        if (client.auth_fd >= 0) {
            (void)write_all_best_effort(client.auth_fd, &one, sizeof one);
        }
    });
}

void unlock_now(Client& client)
{
    stop_repeat(client);
    if (!client.machine.request_unlock() || client.lock == nullptr) {
        client.failed = true;
        client.checking = false;
        repaint(client);
        return;
    }
    ext_session_lock_v1_unlock_and_destroy(client.lock);
    client.lock = nullptr;
    destroy_roles(client);
    client.needs_unlock_sync = true;
    finish(client, 0);
}

void finish_auth(Client& client)
{
    uint64_t value = 0;
    if (client.auth_fd >= 0) {
        (void)read_once_eintr(client.auth_fd, &value, sizeof value);
    }
    if (client.auth_thread.joinable()) {
        client.auth_thread.join();
    }
    client.checking = false;
    if (!client.auth_ok.load()) {
        client.failed = true;
        {
            std::lock_guard lock(client.auth_mutex);
            client.fail_message = std::move(client.auth_detail);
            client.auth_detail.clear();
        }
        repaint(client);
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
    stop_repeat(*client);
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

void init_compose(Client& client)
{
    if (client.xkb == nullptr) {
        return;
    }
    const char* locale = std::getenv("LC_ALL");
    if (locale == nullptr || locale[0] == '\0') {
        locale = std::getenv("LC_CTYPE");
    }
    if (locale == nullptr || locale[0] == '\0') {
        locale = std::getenv("LANG");
    }
    if (locale == nullptr || locale[0] == '\0') {
        locale = "C";
    }
    client.compose_table = xkb_compose_table_new_from_locale(client.xkb, locale, XKB_COMPOSE_COMPILE_NO_FLAGS);
    if (client.compose_table == nullptr && std::strcmp(locale, "C") != 0) {
        client.compose_table = xkb_compose_table_new_from_locale(client.xkb, "C", XKB_COMPOSE_COMPILE_NO_FLAGS);
    }
    if (client.compose_table != nullptr) {
        client.compose_state = xkb_compose_state_new(client.compose_table, XKB_COMPOSE_STATE_NO_FLAGS);
    }
}

void on_keymap(void* data, wl_keyboard*, uint32_t format, int32_t fd, uint32_t size)
{
    auto* client = static_cast<Client*>(data);
    stop_repeat(*client);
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
    if (client->compose_state != nullptr) {
        xkb_compose_state_reset(client->compose_state);
    }
}

void on_enter(void* data, wl_keyboard*, uint32_t, wl_surface* surface, wl_array*)
{
    auto* client = static_cast<Client*>(data);
    if (client->focus != surface) {
        client->focus = surface;
        schedule_repaint(*client);
    }
}

void on_leave(void* data, wl_keyboard*, uint32_t, wl_surface*)
{
    auto* client = static_cast<Client*>(data);
    stop_repeat(*client);
}

void process_key_press(Client& client, uint32_t key, bool is_repeat)
{
    if (client.key_state == nullptr || !client.machine.saw_locked() || client.checking) {
        return;
    }
    const xkb_keysym_t sym = xkb_state_key_get_one_sym(client.key_state, key + 8);
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
        if (!is_repeat) {
            begin_auth(client);
        }
        return;
    }
    client.failed = false;
    client.fail_message.clear();
    if (sym == XKB_KEY_Escape || ((sym == XKB_KEY_u || sym == XKB_KEY_U) && control_held(client))) {
        if (client.compose_state != nullptr) {
            xkb_compose_state_reset(client.compose_state);
        }
        client.password.wipe();
        schedule_repaint(client);
        return;
    }
    if (sym == XKB_KEY_BackSpace) {
        if (client.compose_state != nullptr) {
            xkb_compose_state_reset(client.compose_state);
        }
        client.password.pop_codepoint();
        schedule_repaint(client);
        return;
    }
    char utf8[64] = {};
    int n = 0;
    bool handled_by_compose = false;
    if (client.compose_state != nullptr && xkb_compose_state_feed(client.compose_state, sym) == XKB_COMPOSE_FEED_ACCEPTED) {
        const xkb_compose_status status = xkb_compose_state_get_status(client.compose_state);
        if (status == XKB_COMPOSE_COMPOSING) {
            return;
        }
        if (status == XKB_COMPOSE_CANCELLED) {
            xkb_compose_state_reset(client.compose_state);
            return;
        }
        if (status == XKB_COMPOSE_COMPOSED) {
            n = xkb_compose_state_get_utf8(client.compose_state, utf8, sizeof utf8);
            xkb_compose_state_reset(client.compose_state);
            handled_by_compose = true;
        }
    }
    if (!handled_by_compose) {
        n = xkb_state_key_get_utf8(client.key_state, key + 8, utf8, sizeof utf8);
    }
    if (n <= 0 || n >= static_cast<int>(sizeof utf8)) {
        explicit_bzero(utf8, sizeof utf8);
        return;
    }
    if (n == 1 && (static_cast<unsigned char>(utf8[0]) < 0x20 || static_cast<unsigned char>(utf8[0]) == 0x7f)) {
        explicit_bzero(utf8, sizeof utf8);
        return;
    }
    client.password.append_utf8(std::string_view(utf8, static_cast<std::size_t>(n)));
    explicit_bzero(utf8, sizeof utf8);
    schedule_repaint(client);
}

void on_key(void* data, wl_keyboard*, uint32_t, uint32_t, uint32_t key, uint32_t state)
{
    auto* client = static_cast<Client*>(data);
    if (state == WL_KEYBOARD_KEY_STATE_RELEASED) {
        if (client->repeating && client->repeat_key == key) {
            stop_repeat(*client);
        }
        return;
    }
    if (state != WL_KEYBOARD_KEY_STATE_PRESSED || client->key_state == nullptr || !client->machine.saw_locked() ||
        client->checking) {
        return;
    }
    stop_repeat(*client);
    const xkb_keysym_t sym = xkb_state_key_get_one_sym(client->key_state, key + 8);
    process_key_press(*client, key, false);
    if (client->running && !client->checking && sym != XKB_KEY_Return && sym != XKB_KEY_KP_Enter &&
        sym != XKB_KEY_Escape) {
        start_repeat(*client, key);
    }
}

void on_modifiers(void* data, wl_keyboard*, uint32_t, uint32_t depressed, uint32_t latched, uint32_t locked,
                  uint32_t group)
{
    auto* client = static_cast<Client*>(data);
    const bool prev_caps = client->caps_lock;
    if (client->key_state != nullptr) {
        xkb_state_update_mask(client->key_state, depressed, latched, locked, 0, 0, group);
        client->caps_lock = xkb_state_led_name_is_active(client->key_state, XKB_LED_NAME_CAPS) == 1;
    }
    if (client->caps_lock != prev_caps) {
        schedule_repaint(*client);
    }
}

void on_repeat(void* data, wl_keyboard*, int32_t rate, int32_t delay)
{
    auto* client = static_cast<Client*>(data);
    client->repeat_rate = rate;
    client->repeat_delay = delay;
    if (rate <= 0) {
        stop_repeat(*client);
    }
}

const wl_keyboard_listener kKeyboardListener{on_keymap, on_enter, on_leave, on_key, on_modifiers, on_repeat};

void release_keyboard(Client& client)
{
    stop_repeat(client);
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
        (void)wl_display_flush(client->display);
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

void on_global(void* data, wl_registry* registry, uint32_t name, const char* interface, uint32_t version)
{
    auto* client = static_cast<Client*>(data);
    if (std::strcmp(interface, wl_compositor_interface.name) == 0 && client->compositor == nullptr) {
        client->compositor = static_cast<wl_compositor*>(
            wl_registry_bind(registry, name, &wl_compositor_interface, std::min(version, 6u)));
    } else if (std::strcmp(interface, wl_shm_interface.name) == 0 && client->shm == nullptr) {
        client->shm = static_cast<wl_shm*>(wl_registry_bind(registry, name, &wl_shm_interface, 1));
    } else if (std::strcmp(interface, wl_seat_interface.name) == 0 && client->seat == nullptr) {
        client->seat = static_cast<wl_seat*>(
            wl_registry_bind(registry, name, &wl_seat_interface, std::min(version, 5u)));
        wl_seat_add_listener(client->seat, &kSeatListener, client);
    } else if (std::strcmp(interface, wp_fractional_scale_manager_v1_interface.name) == 0 &&
               client->fractional_manager == nullptr) {
        client->fractional_manager = static_cast<wp_fractional_scale_manager_v1*>(
            wl_registry_bind(registry, name, &wp_fractional_scale_manager_v1_interface, 1));
    } else if (std::strcmp(interface, wp_viewporter_interface.name) == 0 && client->viewporter == nullptr) {
        client->viewporter =
            static_cast<wp_viewporter*>(wl_registry_bind(registry, name, &wp_viewporter_interface, 1));
    } else if (std::strcmp(interface, wl_output_interface.name) == 0) {
        auto output = std::make_unique<Output>();
        output->client = client;
        output->id = name;
        output->output = static_cast<wl_output*>(
            wl_registry_bind(registry, name, &wl_output_interface, std::min(version, 4u)));
        Output* raw = output.get();
        client->outputs.push_back(std::move(output));
        wl_output_add_listener(raw->output, &kOutputListener, client);
        if (client->lock != nullptr) {
            make_lock_surface(*client, *raw);
            (void)wl_display_flush(client->display);
        }
    } else if (std::strcmp(interface, ext_session_lock_manager_v1_interface.name) == 0 && client->manager == nullptr) {
        client->manager = static_cast<ext_session_lock_manager_v1*>(
            wl_registry_bind(registry, name, &ext_session_lock_manager_v1_interface, 1));
    }
}

void on_global_remove(void* data, wl_registry*, uint32_t name)
{
    auto* client = static_cast<Client*>(data);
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
    std::erase_if(client->outputs, [id](const std::unique_ptr<Output>& output) { return output->id == id; });
    maybe_ready(*client);
    repaint(*client);
}

const wl_registry_listener kRegistryListener{on_global, on_global_remove};

void sync_unlock(Client& client)
{
    if (!client.needs_unlock_sync || client.display == nullptr) {
        return;
    }
    const int synced = wl_display_roundtrip(client.display);
    if (synced < 0 && !client.saw_finished) {
        const int err = wl_display_get_error(client.display);
        if (client.machine.unlock_was_sent() && err == EPROTO) {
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

void mark_display_failed(Client& client)
{
    if (client.machine.unlock_was_sent()) {
        client.machine.unlock_already_gone();
        client.code = 0;
    } else {
        client.code = 2;
    }
    client.running = false;
}

} // namespace

int run_session(const SessionRequest& request)
{
    if (request.ready_fd >= 0) {
        (void)fcntl(request.ready_fd, F_SETFD, FD_CLOEXEC);
    }
    if (request.unlock_fd >= 0) {
        (void)fcntl(request.unlock_fd, F_SETFD, FD_CLOEXEC);
    }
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
    if (client.request.clock_tick_key) {
        client.last_clock_key = client.request.clock_tick_key();
    }
    client.lock = ext_session_lock_manager_v1_lock(client.manager);
    ext_session_lock_v1_add_listener(client.lock, &kLockListener, &client);
    for (auto& output : client.outputs) {
        make_lock_surface(client, *output);
    }
    while (client.running) {
        while (client.running && wl_display_prepare_read(client.display) != 0) {
            if (wl_display_dispatch_pending(client.display) < 0) {
                mark_display_failed(client);
            }
        }
        if (!client.running) {
            break;
        }
        bool need_flush = false;
        while (wl_display_flush(client.display) < 0) {
            if (errno == EAGAIN) {
                need_flush = true;
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            wl_display_cancel_read(client.display);
            mark_display_failed(client);
            break;
        }
        if (!client.running) {
            break;
        }

        pollfd fds[4] = {};
        fds[0].fd = wl_display_get_fd(client.display);
        fds[0].events = static_cast<short>(POLLIN | (need_flush ? POLLOUT : 0));
        nfds_t count = 1;
        int auth_idx = -1;
        int repeat_idx = -1;
        int unlock_idx = -1;
        if (client.checking && client.auth_fd >= 0) {
            auth_idx = static_cast<int>(count);
            fds[count].fd = client.auth_fd;
            fds[count].events = POLLIN;
            ++count;
        }
        if (client.repeating && client.repeat_fd >= 0) {
            repeat_idx = static_cast<int>(count);
            fds[count].fd = client.repeat_fd;
            fds[count].events = POLLIN;
            ++count;
        }
        if (client.unlock_fd_active && client.request.unlock_fd >= 0) {
            unlock_idx = static_cast<int>(count);
            fds[count].fd = client.request.unlock_fd;
            fds[count].events = POLLIN;
            ++count;
        }

        const int waited = poll(fds, count, 1000);
        if (waited < 0) {
            wl_display_cancel_read(client.display);
            if (errno == EINTR) {
                continue;
            }
            mark_display_failed(client);
            break;
        }
        if (waited > 0 && (fds[0].revents & POLLIN) != 0) {
            if (wl_display_read_events(client.display) < 0) {
                mark_display_failed(client);
                break;
            }
        } else {
            wl_display_cancel_read(client.display);
            if (waited > 0 && (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
                mark_display_failed(client);
                break;
            }
        }
        if (wl_display_dispatch_pending(client.display) < 0 && client.running) {
            mark_display_failed(client);
            break;
        }
        if (client.running && auth_idx >= 0 && waited > 0 && (fds[auth_idx].revents & POLLIN) != 0) {
            finish_auth(client);
        }
        if (client.running && unlock_idx >= 0 && waited > 0 && (fds[unlock_idx].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            char byte = 0;
            const ssize_t n = read_once_eintr(client.request.unlock_fd, &byte, 1);
            if (n == 1 && byte == 'U' && client.machine.saw_locked()) {
                unlock_now(client);
            } else if (n <= 0) {
                // Daemon exited or closed the pipe; stay locked (fail-closed)
                // and stop polling the closed pipe fd.
                client.unlock_fd_active = false;
            }
        }
        if (client.running && repeat_idx >= 0 && waited > 0 && (fds[repeat_idx].revents & POLLIN) != 0) {
            uint64_t expirations = 0;
            const ssize_t n = read_once_eintr(client.repeat_fd, &expirations, sizeof expirations);
            if (n == static_cast<ssize_t>(sizeof expirations)) {
                const uint64_t steps = std::min<uint64_t>(expirations, 8);
                for (uint64_t i = 0; i < steps && client.running && !client.checking; ++i) {
                    process_key_press(client, client.repeat_key, true);
                }
            }
        }
        if (client.running && client.request.clock_tick_key) {
            const std::string now_key = client.request.clock_tick_key();
            if (now_key != client.last_clock_key) {
                client.needs_repaint = true;
            }
        }
        if (client.running && client.needs_repaint) {
            repaint(client);
        }
    }
    sync_unlock(client);
    if (!client.running) {
        return client.code;
    }
    return client.machine.exit_code().value_or(client.code);
}

} // namespace latch
