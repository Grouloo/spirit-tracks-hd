// GX command streams: everything the game sends the 3D geometry engine for one scene (up to a flush). They are
// recorded to interpolate the game's 30 Hz 3D to 60 Hz (docs/ARCHITECTURE.md §5.3): on a frame where a new scene
// arrives, the scene is replayed through melonDS's geometry engine with its matrices blended towards the previous
// scene, and that polygon list is rendered instead; the next frame (which would repeat the scene) shows the real one.
#pragma once

#include <array>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "GPU3D.h"
#include "gx_match.hpp"

namespace ntr::gx {

struct Scene {
    std::vector<Entry> entries;    // up to and including the flush (0x50)
    std::vector<uint8_t> start;    // the geometry engine's state when its first command ran (see save_state)
    uint32_t num_vertices = 0, num_polygons = 0;  // what it built
    uint64_t vblank = 0;           // the VBlank that swapped it in
    // The screen engine A (the 3D) was on when it was swapped in. Scenes with 3D on both screens alternate: one scene
    // the top screen, the next the bottom one, and those two are never blended.
    bool swap = false;
    bool capture = false;  // a display capture ran since the scene before (3D on both screens, effects)
    // Engine A's sprites (OAM) while this scene was on screen: the game places them in the same tick as it builds the
    // scene, and they change at the same VBlank (taken at the VBlank that replaces the scene).
    std::array<uint16_t, 512> oam{};
    bool has_oam = false;
};

// Sprites of engine A's OAM blended from `old` to `now` by num / den (as the scenes are): each sprite of `now` moves
// back towards the one of `old` that matches it (the same tile, size and attributes, at most 48 pixels away; the same
// slot first), and an affine sprite's matrix with it. Sprites without a match stay as in `now`.
// Returns how many sprites moved.
int blend_oam(const uint16_t* old, const uint16_t* now, uint16_t* out, int num, int den);

class Streams {
public:
    explicit Streams(melonDS::GPU3D& gpu3d);
    ~Streams();
    Streams(const Streams&) = delete;
    Streams& operator=(const Streams&) = delete;

    bool probe = false;        // --gx-probe: log how well consecutive scenes match
    bool check = false;        // --gx-check: replay every scene unchanged and compare the polygon lists
    bool interpolate = false;  // show a blended scene on frames where a new one arrives
    bool display_rate = false; // keep the last two scenes for render_between()
    uint64_t dump_at_vblank = 0;  // debugging: write the first scene swapped in at or after this VBlank to a file
    // Debugging: ST_GX_TRACE=<from>-<to> (VBlanks) writes gx_trace.txt: each blended scene's draws that land away from
    // the straight line between the two scenes (trace_blend), and engine A's sprites as they are blended.
    uint64_t trace_from = 0, trace_to = 0;

    // 3D at the display's refresh rate, between emulated frames. A displayed frame `x` (0 to 1) of an emulated frame
    // after the end of the current one shows the latest two scenes blended: from the one before at the frame the
    // latest arrived, to the latest one frame-gap later (so each scene is fully on screen when the DS would show the
    // next one, as with 60 Hz interpolation). Makes that the render list, calls `render`, and puts the real render
    // list back. Returns what `render` returned, or 0 when there is nothing to blend (the emulated frame is current).
    uint32_t render_between(double x, const std::function<uint32_t()>& render);
    // During render_between's `render`: engine A's sprites blended to the same moment (null: draw them as they are).
    const uint16_t* between_oam() const { return between_oam_on_ ? between_oam_.data() : nullptr; }

    // Logs the statistics every 60 frames.
    void report(uint64_t frame);

    // A view of our own (testing the camera): the game's view turned by `yaw` and `pitch` (degrees) about the point it
    // looks at (straight ahead at the depth of what is in the middle of the picture, taken when the view is turned
    // on), then moved by x, y and `dolly` (units, in the view; dolly towards what it looks at). All 0: the game's own.
    // Every frame shown is the scene replayed with it, interpolated or not.
    struct View {
        double yaw = 0, pitch = 0, x = 0, y = 0, dolly = 0;
        bool on() const { return yaw != 0 || pitch != 0 || x != 0 || y != 0 || dolly != 0; }
    };
    void set_view(const View& v);

    // Smooth cuts: when the camera jumps to another shot of the same place (the train leaving a station: from the
    // platform to behind the train), the view goes from the old shot to the game's camera over kCutFrames frames,
    // turning about the points each looks at, instead of cutting. Not across a fade to somewhere else.
    bool smooth_cuts = false;
    static constexpr int kCutFrames = 42;  // 0.7 s

private:
    static void command_hook(void* self, uint8_t op, uint32_t param);
    static void oam_hook(void* self, int engine, uint16_t* oam);
    static void vblank_hook(void* self, bool flushed);
    void on_command(uint8_t op, uint32_t param);
    void on_vblank(bool flushed);
    bool tracing() const { return trace_ && vblanks_ >= trace_from && vblanks_ <= trace_to; }
    void trace_sprites(const char* what, const uint16_t* old, const uint16_t* now, const uint16_t* out);

    void add_probe(const Scene& prev, const Scene& scene);
    void dump(const Scene& prev, const Scene& scene);
    void check_replay(const Scene& scene);
    void interpolate_scene(const Scene& prev, const Scene& scene);
    bool want_older() const { return interpolate || display_rate; }
    static bool blendable(const Scene& a, const Scene& b);
    // Runs `entries` from `scene`'s start state through the geometry engine and makes the result the render list,
    // keeping the rest of the engine's state as it was. restore_real() brings back the real render list.
    void replay(const Scene& scene, const std::vector<Entry>& entries);
    void restore_real();
    std::vector<Entry> viewed(const std::vector<Entry>& e);  // `e` seen from view_ (as it is when off)
    bool view_active() const { return view_.on() || cut_.on; }
    void check_cut(const Scene& prev, const Scene& scene);  // at a new scene: start a transition?
    double cut_progress() const;                             // 0 to 1 of the transition at the frame being drawn
    void replay_viewed(const Scene& scene) { replay(scene, viewed(scene.entries)); }

    melonDS::GPU3D& g_;
    Scene current_, prev_, older_, oldest_;  // older_: the scene before prev_, oldest_ the one before that
    // Where each entry of prev_ is in older_, and of older_ in oldest_ (entry_map): to tell a slot another object took
    // (blend's `older`).
    std::vector<size_t> prev_to_older_, older_to_oldest_;
    std::vector<Scene> done_;
    bool have_prev_ = false, prev_flushed_ = false, have_older_ = false;
    bool capture_seen_ = false;  // a display capture ran since the last scene arrived
    uint64_t vblanks_ = 0;

    // Saved around a replay: the engine state, and the real scene's part of vertex and polygon RAM.
    std::vector<uint8_t> post_;
    std::vector<melonDS::Vertex> real_vertices_;
    std::vector<melonDS::Polygon> real_polygons_;
    std::array<melonDS::Polygon*, 2048> real_list_{};
    uint32_t real_count_ = 0, real_bank_ = 0;
    bool restore_pending_ = false;
    // Sprites on an interpolated frame (60 fps): engine A's copy of OAM blended from the previous scene's.
    std::array<uint16_t, 512> oam_from_{};
    int oam_num_ = 0, oam_den_ = 0;  // 0: not this frame
    std::array<uint16_t, 512> between_oam_{};
    bool between_oam_on_ = false;

    // Statistics since the last report.
    std::string pattern_;
    int scenes_ = 0, identical_ = 0;
    uint64_t entries_ = 0, matrix_params_ = 0, vertex_params_ = 0;
    uint64_t same_matrix_ = 0, same_vertex_ = 0;                    // params in identical-opcode pairs
    uint64_t diff_matrix_ = 0, diff_vertex_ = 0, diff_other_ = 0;  // of which changed
    uint64_t diff_projection_ = 0;                                  // of which in the projection matrix
    uint64_t chunk_entries_ = 0, chunk_matched_ = 0;                // in the other pairs
    int checked_ = 0, check_failed_ = 0;
    int interpolated_ = 0, not_interpolated_ = 0, cuts_ = 0, snapped_ = 0, sprites_moved_ = 0, held_ = 0;
    double replay_ms_ = 0;
    std::FILE* trace_ = nullptr;
    View view_;
    double view_depth_ = 0;  // the depth turned about (set when the view is turned on)
    struct Cut {
        bool on = false;
        uint64_t start = 0;  // the VBlank it began
        Camera from;         // the shot it leaves
        double from_depth = 0, to_depth = 0;
        Camera last;         // the camera it showed last (where a transition that starts during one begins)
        double last_depth = 0;
    } cut_;
    double between_x_ = 0;  // (render_between: x of the frame being drawn)
    std::vector<double> trace_out_;  // where the last blended frame drew each draw of its scene (trace_blend)
    uint64_t trace_out_vblank_ = 0;  // that scene's VBlank (0: none)
    uint64_t older_vblank_ = 0;      // the VBlank of the scene before the last one blended
};

}  // namespace ntr::gx
