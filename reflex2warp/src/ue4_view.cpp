#include "ue4_view.h"
#include "hooks.h"
#include "rs.h"
#include "warp.h"
#include <d3d12.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>

namespace r2w::ue4 {
namespace {

struct Matrix {
    float v[16];
    float operator[](int i) const { return v[i]; }
};

Matrix load(const float* src, bool transpose) {
    Matrix m;
    for (int i = 0; i < 16; ++i) m.v[i] = src[transpose ? (i % 4) * 4 + i / 4 : i];
    return m;
}

bool close(float a, float b, float tolerance = 0.0005f) {
    return std::fabs(a - b) <= tolerance;
}

// UE4's TranslatedWorldToClip has its origin at the eye. Its W column is
// the unit forward vector. Standard perspective views have reversed Z.
bool perspective(const Matrix& m) {
    return close(m[15], 0, 0.01f) && m[14] > 0.0001f && m[14] < 10000 &&
           close(m[3] * m[3] + m[7] * m[7] + m[11] * m[11], 1) &&
           close(m[12], 0, 0.02f) && close(m[13], 0, 0.02f);
}

bool inverse_pair(const Matrix& a, const Matrix& b) {
    for (int i = 0; i < 16; ++i) {
        float product = 0;
        for (int k = 0; k < 4; ++k) product += a[4 * (i / 4) + k] * b[4 * k + i % 4];
        if (!close(product, i % 5 == 0 ? 1.0f : 0.0f, 0.002f)) return false;
    }
    return true;
}

// The same view appears in several shader stages. Ignore padding, do not
// merge distinct jitter samples or two cameras looking in the same direction.
bool same(const View& a, const View& b) {
    return a.width == b.width && a.height == b.height &&
           a.offset_x == b.offset_x && a.offset_y == b.offset_y && a.cam.vfov == b.cam.vfov &&
           a.cam.near_dist == b.cam.near_dist &&
           !std::memcmp(a.cam.pos, b.cam.pos, sizeof(a.cam.pos)) &&
           !std::memcmp(a.cam.fwd, b.cam.fwd, sizeof(a.cam.fwd)) &&
           !std::memcmp(a.cam.right, b.cam.right, sizeof(a.cam.right));
}

bool decode_order(const float* data, size_t n, bool transpose, View& out) {
    const Matrix clip = load(data, transpose);
    if (!perspective(clip)) return false;
    // Find WorldToClip by its identical rotation and perspective. Its last
    // row carries the world translation that TranslatedWorldToView omits.
    int world_slot = 0;
    Matrix world{};
    for (int i = 1; i <= 4; ++i) {
        const Matrix m = load(data + 16 * i, transpose);
        int j = 0;
        while (j < 12 && close(m[j], clip[j])) ++j;
        if (j == 12) { world = m; world_slot = i; break; }
    }
    if (!world_slot) return false;
    // The common sequence ends in ViewToClip, ViewToClipNoAA and ClipToView.
    // Match the product and both inverse pairs, not just a projection-shaped
    // block of floats (very common even in unrelated constant buffers).
    for (int i = world_slot + 1; i <= 7 && size_t(i + 7) * 16 <= n; ++i) {
        const Matrix v = load(data + i * 16, transpose);
        if (!close(v[15], 1) || !close(v[3], 0) || !close(v[7], 0) || !close(v[11], 0)) continue;
        const Matrix p = load(data + (i + 4) * 16, transpose);
        if (!(p[0] > 0.05f && p[5] > 0.05f && p[14] > 0 && p[10] <= 1e-5f && p[10] > -0.1f &&
              close(p[11], 1) && close(p[15], 0) && close(p[8], 0, 0.05f) && close(p[9], 0, 0.05f))) continue;
        bool valid = true;
        for (int j : {1, 2, 3, 4, 6, 7, 12, 13}) valid &= close(p[j], 0);
        const Matrix no_aa = load(data + (i + 5) * 16, transpose);
        for (int j = 0; j < 16; ++j)
            if (j != 8 && j != 9) valid &= close(no_aa[j], p[j]);
        if (!valid || !close(no_aa[8], 0) || !close(no_aa[9], 0) ||
            !inverse_pair(v, load(data + (i + 1) * 16, transpose)) ||
            !inverse_pair(p, load(data + (i + 6) * 16, transpose))) continue;
        for (int k = 0; k < 16; k += 4) {
            valid &= close(clip[k], v[k] * p[0] + v[k + 2] * p[8]);
            valid &= close(clip[k + 1], v[k + 1] * p[5] + v[k + 2] * p[9]);
            valid &= close(clip[k + 2], v[k + 2] * p[10] + v[k + 3] * p[14]);
            valid &= close(clip[k + 3], v[k + 2]);
        }
        if (!valid || !close(world[14], world[15] * p[10] + p[14], 0.02f)) continue;
        Matrix w = v;
        w.v[12] = (world[12] - world[15] * p[8]) / p[0];
        w.v[13] = (world[13] - world[15] * p[9]) / p[5];
        w.v[14] = world[15];
        View result{};
        auto& c = result.cam;
        if (!hooks::decode_camera(w.v, no_aa.v, 1, c) || !c.depth_ok || !c.position_ok) continue;
        // UE4 is Z-up. A mirrored view reverses the basis.
        const auto& r = c.right;
        const auto& u = c.up;
        const auto& f = c.fwd;
        const float handed = (r[1]*u[2]-r[2]*u[1])*f[0] + (r[2]*u[0]-r[0]*u[2])*f[1] + (r[0]*u[1]-r[1]*u[0])*f[2];
        if (handed < 0.99f || u[2] < 0 || std::fabs(r[2]) > 0.35f) continue;
        c.up_axis = 2;
        c.pitch = std::asin(std::clamp(f[2], -1.0f, 1.0f));
        c.ue4 = true;
        result.offset_x = p[8] - no_aa[8];
        result.offset_y = p[9] - no_aa[9];
        // ViewForward/Up/Right and WorldCameraOrigin precede the previous
        // frame's matrices. Prefer the original position over a large-world
        // dot product, but only if both representations agree.
        for (size_t k = (i + 7) * 16; k + 12 <= n && k < (i + 17) * 16; k += 4) {
            bool axes = true;
            for (int j = 0; j < 3; ++j)
                axes &= close(data[k+j], f[j]) && close(data[k+4+j], u[j]) && close(data[k+8+j], r[j]);
            if (!axes) continue;
            const float dist = std::max({std::fabs(c.pos[0]), std::fabs(c.pos[1]), std::fabs(c.pos[2])});
            for (size_t a = k + 20; a + 3 <= n && a <= k + 48; a += 4) {
                bool ok = true;
                for (int j = 0; j < 3; ++j) ok &= close(data[a+j], c.pos[j], 0.01f + dist * 0.000003f);
                if (ok) { std::memcpy(c.pos, data + a, sizeof(c.pos)); break; }
            }
            break;
        }
        // ViewSizeAndInvSize follows ClipToPrevClip. The following pair
        // can be a padded buffer size and must not override the first one.
        for (size_t k = (i + 18) * 16; k + 4 <= n; k += 4) {
            const float x = data[k], y = data[k + 1];
            if (x >= 64 && x <= 32768 && y >= 64 && y <= 32768 && x == int(x) && y == int(y) &&
                close(x * data[k+2], 1) && close(y * data[k+3], 1)) {
                result.width = uint32_t(x);
                result.height = uint32_t(y);
                break;
            }
        }
        // Keep the basis, convert both sides of the depth/translation
        // calculation from centimetres to metres (including the near plane).
        for (float& x : c.pos) x *= 0.01f;
        c.lin_b *= 0.01f;
        c.near_dist *= 0.01f;
        out = result;
        return true;
    }
    return false;
}
}  // namespace

bool decode(const float* data, size_t bytes, View& out) {
    if (!data || bytes < 9 * sizeof(Matrix)) return false;
    const size_t n = std::min(bytes, kPrefix) / sizeof(float);
    return decode_order(data, n, false, out) || decode_order(data, n, true, out);
}

void Candidates::add(const View& view) {
    for (int i = 0; i < count; ++i) if (same(view, views[i])) return;
    if (count == 12) { overflow = true; return; }
    views[count++] = view;
}

const View* Candidates::select(const Frame& frame, Rejection* reason) const {
    if (reason) *reason = overflow ? Rejection::ambiguous : count ? Rejection::size : Rejection::no_view;
    if (overflow || !frame.width || !frame.height) return nullptr;
    const View* selected = nullptr;
    int best = 0;
    for (int i = 0; i < count; ++i) {
        const View& v = views[i];
        if (std::fabs(v.cam.aspect * frame.height / frame.width - 1) > 0.04f) continue;
        if (v.width && (v.width != frame.width || v.height != frame.height)) continue;
        if (reason) *reason = Rejection::jitter;
        const float dx = v.offset_x * frame.width * 0.5f, dy = -v.offset_y * frame.height * 0.5f;
        const bool jittered = frame.jitter_known && (std::fabs(frame.jitter_x) > 0.001f || std::fabs(frame.jitter_y) > 0.001f);
        const bool aligned = close(dx, frame.jitter_x, 0.01f) && close(dy, frame.jitter_y, 0.01f);
        const bool reversed = close(dx, -frame.jitter_x, 0.01f) && close(dy, -frame.jitter_y, 0.01f);
        if (frame.jitter_known && !aligned && !reversed) continue;
        if (!v.width && !jittered) continue;
        const int rank = (v.width ? 4 : 0) + (jittered ? (aligned ? 2 : 1) : 0);
        if (rank == best) selected = nullptr;
        if (rank > best) { selected = &v; best = rank; }
    }
    if (reason && best) *reason = selected ? Rejection::none : Rejection::ambiguous;
    return selected;
}

namespace {
using namespace reshade::api;

// Root descriptors have no length on D3D12. Never walk a GPU virtual
// address or keep a mapped pointer after the callback. Only look at a
// bounded prefix of a live, CPU-visible upload allocation.
std::atomic<device*> g_device{nullptr};
std::atomic<uint64_t> g_epoch{0};
std::atomic<unsigned> g_bound[3]{}, g_reads{0};
std::mutex g_mutex;
Candidates g_candidates;
Status g_stats;
uint64_t g_serial = 0;
int64_t g_last_report = 0, g_started = 0;
unsigned g_missed = 0;
bool g_registered = false;

void end_batch() {
    g_epoch.store(0);
    g_candidates.count = 0;
    g_candidates.overflow = false;
    for (auto& n : g_bound) n = 0;
    g_reads = 0;
}

void stop_listening() {
    end_batch();
    if (g_stats.listening) camera::release_ue4();
    g_stats = {};
    g_missed = 0;
    g_last_report = 0;
}

void inspect(device* dev, const descriptor_table_update& update, int kind, uint64_t epoch) {
    if (!epoch || t_own_commands || update.type != descriptor_type::constant_buffer ||
        !update.descriptors || !update.count || dev != g_device.load(std::memory_order_relaxed)) return;
    struct Seen { uint64_t epoch, resource, offset; };
    static thread_local Seen cache[256]{};
    constexpr unsigned limits[] = {384, 192, 96}; // graphics, compute, descriptor creation
    constexpr size_t min_bytes = 9 * sizeof(Matrix);
    const auto* ranges = static_cast<const buffer_range*>(update.descriptors);
    for (uint32_t i = 0; i < update.count; ++i) {
        if (g_bound[kind].load(std::memory_order_relaxed) >= limits[kind]) return;
        const auto& range = ranges[i];
        if (!range.buffer.handle || range.offset % 256 || range.size < min_bytes) continue;
        const uint64_t handle = range.buffer.handle;
        Seen& last = cache[((handle >> 6) ^ ((range.offset >> 8) * 2654435761u)) % 256];
        if (last.epoch == epoch && last.resource == handle && last.offset == range.offset) continue;
        if (g_bound[kind].fetch_add(1, std::memory_order_relaxed) >= limits[kind]) return;
        // A CBV can be created before its contents are written. A later
        // root binding must still examine it even if creation saw no view.
        if (kind != 2) last = {epoch, handle, range.offset};
        const auto desc = dev->get_resource_desc(range.buffer);
        if (desc.type != resource_type::buffer || desc.heap != memory_heap::upload ||
            range.offset >= desc.buffer.size) continue;
        const size_t bytes = size_t(std::min({range.size, desc.buffer.size - range.offset, uint64_t(kPrefix)}));
        if (bytes < min_bytes) continue;
        auto* buffer = reinterpret_cast<ID3D12Resource*>(handle);
        const D3D12_RANGE read{SIZE_T(range.offset), SIZE_T(range.offset) + bytes}, no_write{};
        void* ptr = nullptr;
        if (FAILED(buffer->Map(0, &read, &ptr))) continue;
        alignas(16) float data[kPrefix / sizeof(float)];
        bool possible = false;
        if (ptr) {
            const auto* src = static_cast<const uint8_t*>(ptr) + range.offset;
            // Upload memory can be write-combined. Reject non-view CBVs
            // after one cache line instead of reading the whole block.
            std::memcpy(data, src, sizeof(Matrix));
            possible = perspective(load(data, false)) || perspective(load(data, true));
            if (possible) std::memcpy(data + 16, src + sizeof(Matrix), bytes - sizeof(Matrix));
        }
        buffer->Unmap(0, &no_write);
        g_reads.fetch_add(1, std::memory_order_relaxed);
        View view{};
        if (!possible || !decode(data, bytes, view)) continue;
        std::lock_guard<std::mutex> lock(g_mutex);
        if (epoch == g_epoch.load()) g_candidates.add(view);
    }
}

void on_push(command_list* cmd, shader_stage stages, pipeline_layout, uint32_t, const descriptor_table_update& update) {
    const uint64_t epoch = g_epoch.load();
    if (epoch && update.type == descriptor_type::constant_buffer)
        inspect(cmd->get_device(), update, (stages & shader_stage::compute) != shader_stage(0) ? 1 : 0, epoch);
}

bool on_update(device* dev, uint32_t count, const descriptor_table_update* updates) {
    const uint64_t epoch = g_epoch.load();
    if (epoch && updates)
        for (uint32_t i = 0; i < count; ++i) inspect(dev, updates[i], 2, epoch);
    return false;
}
}  // namespace

void register_events() {
    // Packaged Unreal games run from <project>/Binaries/Win64. Avoid even
    // enabling ReShade's root-descriptor tracking in unrelated applications.
    const auto dir = listed_module_folder(nullptr);
    constexpr wchar_t tail[] = L"\\Binaries\\Win64\\";
    if (dir.size() < std::size(tail) - 1 || _wcsicmp(dir.c_str() + dir.size() - (std::size(tail) - 1), tail)) return;
    reshade::register_event<reshade::addon_event::push_descriptors>(on_push);
    reshade::register_event<reshade::addon_event::update_descriptor_tables>(on_update);
    g_registered = true;
}

void unregister_events() {
    if (!g_registered) return;
    reshade::unregister_event<reshade::addon_event::update_descriptor_tables>(on_update);
    reshade::unregister_event<reshade::addon_event::push_descriptors>(on_push);
    g_registered = false;
}

void attach(reshade::api::device* dev) {
    if (!g_registered || !dev || dev->get_api() != reshade::api::device_api::d3d12) return;
    const auto dir = listed_module_folder(nullptr);
    const DWORD attr = GetFileAttributesW((dir + L"..\\..\\Content\\Paks").c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_device.load() == dev) return;
    stop_listening();
    g_device = dev;
}

void detach(reshade::api::device* dev) {
    std::lock_guard<std::mutex> lock(g_mutex);
    if (dev != g_device.load()) return;
    stop_listening();
    g_device = nullptr;
}

bool available() { return g_device.load(std::memory_order_relaxed) != nullptr; }

void suspend() {
    if (!g_epoch.load()) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    stop_listening();
}

Status status() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_stats;
}

bool evaluate(const Frame& frame, uint64_t present, camera::FrameCam& out) {
    if (!available()) return false;
    if (!frame.width || !frame.height) { suspend(); return false; }
    Status report{};
    uint32_t seen_w = 0, seen_h = 0;
    float seen_x = 0, seen_y = 0;
    bool match = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (!g_device.load()) return false;
        if (g_stats.listening) {
            g_stats.roots += g_bound[0].load() + g_bound[1].load();
            g_stats.descriptors += g_bound[2].load();
            g_stats.reads += g_reads.load();
            g_stats.views += g_candidates.count;
            ++g_stats.samples;
            Rejection reason = Rejection::expired;
            const View* view = ms_since(g_started) <= 250.0 ? g_candidates.select(frame, &reason) : nullptr;
            if (view) {
                out = view->cam;
                out.present = present;
                out.qpc = qpc_now();
                match = true;
                ++g_stats.matches;
                g_missed = 0;
            } else if (g_stats.matches && ++g_missed == 3) {
                // One unavailable camera should skip correction, not mix
                // sources. A longer gap should let the fallback run again
                // without waiting for the camera history to expire.
                camera::release_ue4();
            }
            switch (reason) {
                case Rejection::no_view: ++g_stats.no_view; break;
                case Rejection::size: ++g_stats.wrong_size; break;
                case Rejection::jitter: ++g_stats.wrong_jitter; break;
                case Rejection::ambiguous: ++g_stats.ambiguous; break;
                case Rejection::expired: ++g_stats.expired; break;
                default: break;
            }
            if (ms_since(g_last_report) >= 5000.0 || (match && g_stats.matches == 1)) {
                report = g_stats;
                if (g_candidates.count) {
                    const auto& seen = view ? *view : g_candidates.views[g_candidates.count - 1];
                    seen_w = seen.width;
                    seen_h = seen.height;
                    seen_x = seen.offset_x * frame.width * 0.5f;
                    seen_y = -seen.offset_y * frame.height * 0.5f;
                }
                g_last_report = qpc_now();
            }
        }
        end_batch();
        g_stats.listening = true;
        g_started = qpc_now();
        g_epoch = ++g_serial;
    }
    if (report.samples)
        logf(Log::info, "UE4 view: matched %u/%u DLSS frames, %u views, %u mapped, %u root CBVs, %u descriptors, "
             "misses: no view %u, size %u, jitter %u, ambiguous %u, expired %u; "
             "render %ux%u, jitter %s (%.4f %.4f), candidate %ux%u (%.4f %.4f), current FOV %.1f, near %.4f",
             report.matches, report.samples, report.views, report.reads, report.roots, report.descriptors,
             report.no_view, report.wrong_size, report.wrong_jitter, report.ambiguous, report.expired,
             frame.width, frame.height, frame.jitter_known ? "known" : "missing", frame.jitter_x, frame.jitter_y,
             seen_w, seen_h, seen_x, seen_y,
             match ? out.vfov * 57.29578f : 0.0f, match ? out.near_dist : 0.0f);
    return match;
}
}  // namespace r2w::ue4
