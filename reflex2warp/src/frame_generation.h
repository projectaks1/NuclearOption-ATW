#pragma once

#include <cstdint>

namespace r2w::fg {

// Count complete groups of presents between successive Reflex markers. The first
// group can be partial. One short group should not change the next frame's timing.
struct Cadence {
    uint32_t index = 0, place = 0, size = 0;
    uint32_t candidate = 0, repeats = 0, estimate = 0;
    bool have_index = false, complete = false, reported = false;

    uint32_t next(uint32_t frame, uint32_t batch_size = 0) {
        if (have_index && frame == index) {
            ++place;
            return 0;
        }
        const bool adjacent = have_index && frame == index + 1;
        const uint32_t count = adjacent && complete ? place + 1 : 0;
        if (count && count <= 8) {
            repeats = count == candidate ? repeats + 1 : 1;
            candidate = count;
            if (repeats >= 2) estimate = count;
        } else {
            repeats = 0;
            if (!adjacent) estimate = 0;
        }
        // Dynamic MFG can change the multiplier every game frame. A verified
        // count belongs only to this token. Never retime a group partway through
        // or let a single report change the independent marker-based estimate.
        reported = batch_size >= 2 && batch_size <= 8;
        size = reported ? batch_size : estimate;
        complete = adjacent;
        have_index = true;
        index = frame;
        place = 0;
        return count;
    }

    bool generated() const { return place + 1 < size; }
    bool original() const { return size && place + 1 == size; }
    float fraction() const { return generated() ? float(place + 1) / float(size) : 1.0f; }
};

// The presenter's next picture among the sets the GPU has finished (`seq`: their publication numbers, 0 for none),
// newer than the one on screen (`shown`): the newest; with frame generation (`in_order`) the oldest not shown yet,
// so that two pictures finished within one refresh are both shown (the newest alone would leave one out and show
// the next one twice), but at most `behind` pictures behind the newest: the older ones are then left out.
// -1: nothing newer.
inline int next_picture(const uint64_t* seq, const bool* finished, int n, uint64_t shown, bool in_order, int behind = 1) {
    int order[16];
    int count = 0;
    for (int i = 0; i < n && count < 16; ++i) {
        if (!finished[i] || seq[i] <= shown) continue;
        int k = count++;
        for (; k > 0 && seq[order[k - 1]] > seq[i]; --k) order[k] = order[k - 1];
        order[k] = i;
    }
    if (!count) return -1;
    if (!in_order) return order[count - 1];
    const int k = count - 1 - behind;
    return order[k > 0 ? k : 0];
}

// Only the game's alpha mask can confirm a menu under FG. A difference
// between interpolated and rendered colour can cover the entire scene.
struct Menu {
    uint32_t index = 0;
    unsigned high = 0, low = 0;
    bool paused = false;

    void observe(uint32_t frame, bool large) {
        if ((high || low) && frame == index) return;
        if (frame != index + 1) *this = {};
        index = frame;
        if (large) {
            low = 0;
            if (++high >= 3) paused = true;
        } else {
            high = 0;
            if (++low >= 2) paused = false;
        }
    }
};

}  // namespace r2w::fg
