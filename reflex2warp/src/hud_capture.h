#pragma once
// Finds the moment a game has finished its 3D picture but has not yet drawn its HUD, and copies the
// picture then. That copy is the HUD-less image Frame Warp moves; the HUD itself stays in place.
//
// Watched with ReShade's command list events, three patterns:
//  * the game draws its picture straight onto the back buffer (a full-screen draw without blending),
//    then its HUD with alpha blending: the back buffer is copied before the first HUD draw;
//  * the game finishes its picture in its own texture and copies that onto the back buffer at the end
//    of the frame: once that texture is known, it is copied before the first alpha-blended draw into it;
//  * the game draws its picture into the back buffer (or a texture of the same size and format) and then
//    composites the HUD with compute shaders. The texture
//    is copied when it turns from a render target into an unordered-access resource.
// Draws with depth testing are never taken for HUD draws, and nothing is copied inside a render pass.
//
// For games where none of this works, a trace writes what one frame does with screen-sized textures to
// ReShade.log (the trace key, F10 by default).
#include "rs.h"
#include <cstdint>

namespace r2w::hud {

void register_events();
void unregister_events();

// Called by main.cpp for the game's (D3D12) swapchain.
void on_init_swapchain(reshade::api::swapchain* swapchain);
void on_destroy_swapchain(reshade::api::swapchain* swapchain);
// Present thread, before the warp. `frame` is the number of the frame being presented.
void on_present(uint64_t frame);

// Writes the next two frames' drawing steps on screen-sized textures to ReShade.log.
void request_trace();

struct Status {
    uint64_t captures_backbuffer = 0;  // copies taken before HUD draws on the back buffer
    uint64_t captures_final = 0;       // copies taken before HUD draws on a game texture copied to the back buffer
    uint64_t captures_compute = 0;     // copies taken before compute shaders changed the finished picture
    uint64_t invalidated = 0;          // copies dropped because the picture was drawn again afterwards
    int finals_known = 0;              // game textures seen being copied onto the back buffer
    int composites_known = 0;          // screen-sized textures that received a full-screen picture
    uint64_t pipelines_known = 0;
    bool tracing = false;
    uint64_t trace_lines = 0;          // lines the last trace wrote
};
Status status();

}  // namespace r2w::hud
