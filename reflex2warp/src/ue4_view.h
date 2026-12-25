#pragma once
// UE4 view uniforms on D3D12, for games that provide neither Streamline
// constants nor direct DLSS camera matrices. Only CPU snapshots cross events.
#include "camera.h"
#include <cstddef>

namespace reshade::api { struct device; }
namespace r2w::ue4 {

struct Frame {
    uint32_t width = 0, height = 0;
    float jitter_x = 0, jitter_y = 0; // DLSS input pixels
    bool jitter_known = false;
};

struct View {
    camera::FrameCam cam;
    float offset_x = 0, offset_y = 0; // projection jitter, NDC
    uint32_t width = 0, height = 0;
};
enum class Rejection { none, no_view, size, jitter, ambiguous, expired };

// Read only the view prefix. Different UE4 branches insert extra matrices.
constexpr size_t kPrefix = 3072;
bool decode(const float* data, size_t bytes, View& out);

// A single evaluation can see several bindings of the same view, as well as
// shadow, reflection and secondary views. A tied result is not a usable camera.
struct Candidates {
    View views[12]{};
    int count = 0;
    bool overflow = false;
    void add(const View& view);
    const View* select(const Frame& frame, Rejection* reason = nullptr) const;
};

struct Status {
    bool listening = false;
    unsigned roots = 0, descriptors = 0, reads = 0, views = 0;
    unsigned samples = 0, matches = 0;
    unsigned no_view = 0, wrong_size = 0, wrong_jitter = 0, ambiguous = 0, expired = 0;
};
Status status();
bool available();
void register_events();
void unregister_events();
void attach(reshade::api::device* dev);
void detach(reshade::api::device* dev);
void suspend();
// Consumes the preceding batch once. An empty frame suspends sampling.
bool evaluate(const Frame& frame, uint64_t present, camera::FrameCam& out);

}  // namespace r2w::ue4
