#include "gx_stream.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cmath>
#include <cstring>
#include <string>
#include <cstdlib>
#include <utility>

#include "GPU.h"
#include "gx_hook.hpp"
#include "runtime_internal.hpp"

namespace melonDS {
// (GPU2D_OpenGL.cpp, patched: third_party/CMakeLists.txt) Called with a 2D engine's copy of OAM as it takes it.
void (*FfccOamHook)(void*, int, u16*) = nullptr;
void* FfccOamHookContext = nullptr;
}  // namespace melonDS

namespace ntr::gx {

namespace {

using melonDS::GPU3D;

// The geometry engine's state is plain data after its two references, in two parts around vertex and polygon RAM
// (which are large, so only the parts in use are copied, by the caller): from the command FIFO up to VertexRAM, and
// from CurVertexRAM to the end. Pointers in it point into the same object, so a copy is only ever loaded back into
// the engine it came from.
std::pair<char*, size_t> head(GPU3D& g) {
    char* b = reinterpret_cast<char*>(&g.CmdFIFO);
    return {b, size_t(reinterpret_cast<char*>(&g.VertexRAM) - b)};
}
std::pair<char*, size_t> tail(GPU3D& g) {
    char* b = reinterpret_cast<char*>(&g.CurVertexRAM);
    return {b, size_t(reinterpret_cast<char*>(&g.FlushAttributes + 1) - b)};
}

void save_state(GPU3D& g, std::vector<uint8_t>& out) {
    const auto [hb, hn] = head(g);
    const auto [tb, tn] = tail(g);
    out.resize(hn + tn);
    std::memcpy(out.data(), hb, hn);
    std::memcpy(out.data() + hn, tb, tn);
}

void load_state(GPU3D& g, const std::vector<uint8_t>& in) {
    const auto [hb, hn] = head(g);
    const auto [tb, tn] = tail(g);
    std::memcpy(hb, in.data(), hn);
    std::memcpy(tb, in.data() + hn, tn);
}

// The type of a GX FIFO entry (private to GPU3D, but its FIFOs are public).
template <typename T, melonDS::u32 N>
T fifo_entry_type(const melonDS::FIFO<T, N>&);
using CmdEntry = decltype(fifo_entry_type(std::declval<GPU3D&>().CmdPIPE));

// A hash of the render list: everything the renderers read from the polygons and their vertices.
uint64_t hash_render_list(const GPU3D& g) {
    uint64_t h = 1469598103934665603ull;
    const auto mix = [&](const void* p, size_t n) {
        const auto* b = static_cast<const uint8_t*>(p);
        for (size_t i = 0; i < n; i++) {
            h ^= b[i];
            h *= 1099511628211ull;
        }
    };
    const auto val = [&](auto v) { mix(&v, sizeof v); };
    val(g.RenderNumPolygons);
    for (uint32_t i = 0; i < g.RenderNumPolygons; i++) {
        const melonDS::Polygon& p = *g.RenderPolygonRAM[i];
        val(p.NumVertices);
        mix(p.FinalZ, sizeof(int32_t) * std::min<uint32_t>(p.NumVertices, 10));
        mix(p.FinalW, sizeof(int32_t) * std::min<uint32_t>(p.NumVertices, 10));
        val(p.WBuffer), val(p.Attr), val(p.TexParam), val(p.TexPalette), val(p.Degenerate), val(p.FacingView);
        val(p.Translucent), val(p.IsShadowMask), val(p.IsShadow), val(p.Type), val(p.VTop), val(p.VBottom);
        val(p.YTop), val(p.YBottom), val(p.XTop), val(p.XBottom), val(p.SortKey);
        for (uint32_t v = 0; v < p.NumVertices && v < 10; v++) {
            const melonDS::Vertex& x = *p.Vertices[v];
            mix(x.Position, sizeof x.Position), mix(x.Color, sizeof x.Color), mix(x.TexCoords, sizeof x.TexCoords);
            val(x.Clipped);
            mix(x.FinalPosition, sizeof x.FinalPosition), mix(x.FinalColor, sizeof x.FinalColor);
            mix(x.HiresPosition, sizeof x.HiresPosition);
        }
    }
    return h;
}

}  // namespace

// ---------------------------------------------------------------------------------------------------------------
// Recording

Streams::Streams(melonDS::GPU3D& gpu3d) : g_(gpu3d) {
    const char* obj = reinterpret_cast<const char*>(&g_);
    const auto [hb, hn] = head(g_);
    const auto [tb, tn] = tail(g_);
    if (hb < obj || hb + hn != reinterpret_cast<const char*>(&g_.VertexRAM) ||
        reinterpret_cast<const char*>(&g_.PolygonRAM) + sizeof g_.PolygonRAM > tb || tb + tn > obj + sizeof g_)
        fatal("melonDS's GPU3D layout changed: update runtime/src/gx_stream.cpp");
    melonDS::FfccGxCommandHookContext = this;
    melonDS::FfccGxCommandHook = &Streams::command_hook;
    melonDS::FfccGxVBlankHook = &Streams::vblank_hook;
    melonDS::FfccOamHookContext = this;
    melonDS::FfccOamHook = &Streams::oam_hook;
    if (const char* env = std::getenv("ST_GX_TRACE")) {
        unsigned long long from = 0, to = 0;
        if (std::sscanf(env, "%llu-%llu", &from, &to) == 2 && to >= from) {
            trace_from = from, trace_to = to;
            trace_ = std::fopen("gx_trace.txt", "w");
            if (trace_) log("gx: tracing VBlanks %llu to %llu into gx_trace.txt\n", from, to);
        }
    }
}

Streams::~Streams() {
    if (restore_pending_) restore_real();
    melonDS::FfccGxCommandHook = nullptr;
    melonDS::FfccGxVBlankHook = nullptr;
    melonDS::FfccGxCommandHookContext = nullptr;
    melonDS::FfccOamHook = nullptr;
    melonDS::FfccOamHookContext = nullptr;
    if (trace_) std::fclose(trace_);
}

void Streams::command_hook(void* self, uint8_t op, uint32_t param) { static_cast<Streams*>(self)->on_command(op, param); }
void Streams::vblank_hook(void* self, bool flushed) { static_cast<Streams*>(self)->on_vblank(flushed); }

void Streams::oam_hook(void* self, int engine, uint16_t* oam) {
    Streams& s = *static_cast<Streams*>(self);
    if (engine != 0) return;
    if (!s.oam_den_) {
        if (s.tracing()) s.trace_sprites("game", nullptr, oam, nullptr);
        return;
    }
    std::array<uint16_t, 512> now;
    std::memcpy(now.data(), oam, sizeof now);
    s.sprites_moved_ += blend_oam(s.oam_from_.data(), now.data(), oam, s.oam_num_, s.oam_den_);
    if (s.tracing()) s.trace_sprites("blended", s.oam_from_.data(), now.data(), oam);
}

// One line: every sprite shown (slot:x,y), and for a blended frame where it was in `old` (the same slot) and where it
// was drawn.
void Streams::trace_sprites(const char* what, const uint16_t* old, const uint16_t* now, const uint16_t* out) {
    const auto pos = [](const uint16_t* o, int i, int& x, int& y) {
        const uint16_t a0 = o[i * 4], a1 = o[i * 4 + 1];
        if (!(a0 & 0x100) && (a0 & 0x200)) return false;
        y = a0 & 0xFF;
        if (y >= 192) y -= 256;
        x = a1 & 0x1FF;
        if (x >= 256) x -= 512;
        return true;
    };
    std::fprintf(trace_, "vb %llu sprites %s:", (unsigned long long)vblanks_, what);
    for (int i = 0; i < 128; i++) {
        int x, y;
        if (!pos(now, i, x, y)) continue;
        std::fprintf(trace_, " %d:%d,%d t%03x", i, x, y, now[i * 4 + 2] & 0x3FF);
        int ox, oy, dx, dy;
        if (old && pos(old, i, ox, oy) && (ox != x || oy != y)) std::fprintf(trace_, " was %d,%d", ox, oy);
        if (out && pos(out, i, dx, dy) && (dx != x || dy != y)) std::fprintf(trace_, " drawn %d,%d", dx, dy);
    }
    std::fprintf(trace_, "\n");
}

void Streams::on_command(uint8_t op, uint32_t param) {
    if (current_.entries.empty() && (check || interpolate || display_rate || view_.on() || smooth_cuts))
        save_state(g_, current_.start);
    current_.entries.push_back({op, param});
    if (op != 0x50) return;
    // (The flush itself has not run yet; everything before it has.)
    current_.num_vertices = g_.NumVertices;
    current_.num_polygons = g_.NumPolygons;
    done_.push_back(std::move(current_));
    current_ = {};
    current_.entries.reserve(done_.back().entries.size());
}

void Streams::on_vblank(bool flushed) {
    ++vblanks_;
    if (tracing()) {
        // Both 2D engines' layers: display control, each BG's scroll, and BG2/3's affine origin and matrix.
        for (const melonDS::GPU2D* u : {&g_.GPU.GPU2D_A, &g_.GPU.GPU2D_B}) {
            std::fprintf(trace_, "vb %llu bg%c dispcnt %08x", (unsigned long long)vblanks_, u == &g_.GPU.GPU2D_A ? 'A' : 'B',
                         u->DispCnt);
            for (int k = 0; k < 4; k++) std::fprintf(trace_, " bg%d %04x %d,%d", k, u->BGCnt[k], u->BGXPos[k], u->BGYPos[k]);
            for (int k = 0; k < 2; k++)
                std::fprintf(trace_, " ref%d %.2f,%.2f [%d %d %d %d]", k + 2, u->BGXRef[k] / 256.0, u->BGYRef[k] / 256.0,
                             u->BGRotA[k], u->BGRotB[k], u->BGRotC[k], u->BGRotD[k]);
            std::fprintf(trace_, "\n");
        }
    }
    // The frame after one with blended sprites shows the game's own again: the 2D engine copies OAM afresh.
    if (oam_den_) {
        oam_den_ = 0;
        g_.GPU.OAMDirty |= 1;
    }
    // The frame after an interpolated one shows the real scene, unless a new scene replaced it already.
    if (restore_pending_) {
        if (!flushed) restore_real();
        restore_pending_ = false;
    }
    // (Still set at this point of a frame that captured: GPU::StartScanline clears it after GPU3D::VBlank.)
    if (g_.GPU.CaptureEnable) capture_seen_ = true;
    if (done_.empty()) {
        // A view of our own: the scene on screen, seen from it, this frame too.
        if (view_active() && !display_rate && have_prev_ && prev_flushed_ && !flushed && !prev_.start.empty()) replay_viewed(prev_);
        return;
    }
    Scene scene = std::move(done_.back());
    const size_t flushes = done_.size();
    done_.clear();
    scene.vblank = vblanks_;
    scene.swap = g_.GPU.ScreenSwap;
    scene.capture = capture_seen_;
    capture_seen_ = false;
    if (tracing())
        std::fprintf(trace_, "vb %llu: new scene (%zu entries, %zu flushes this frame, %s, screen swap %d), previous at vb %llu\n",
                     (unsigned long long)vblanks_, scene.entries.size(), flushes, flushed ? "swapped" : "not swapped",
                     int(scene.swap), (unsigned long long)prev_.vblank);
    // (The game has not written the new scene's sprites yet: OAM still holds the outgoing scene's.)
    if (have_prev_) {
        std::memcpy(prev_.oam.data(), g_.GPU.OAM, sizeof prev_.oam);
        prev_.has_oam = true;
    }
    if (have_prev_ && flushed && smooth_cuts) check_cut(prev_, scene);
    // Debugging: ST_FAKE_CUT=<VBlank> starts a transition there, from the game's view turned 70 degrees about what it
    // looks at (and tilted 20) to the game's own: the path a real cut takes.
    static const unsigned long long fake_cut = std::getenv("ST_FAKE_CUT") ? std::strtoull(std::getenv("ST_FAKE_CUT"), nullptr, 10) : 0;
    if (fake_cut && have_prev_ && flushed && smooth_cuts && vblanks_ >= fake_cut && !cut_.on && cut_.start < fake_cut) {
        Camera game;
        if (scene_camera(prev_.entries, game)) {
            double depth = middle_depth_of(prev_.entries);
            if (std::isnan(depth)) depth = -12;
            const View saved = view_;
            const double saved_depth = view_depth_;
            view_ = {70, 20, 0, 0, 0};
            view_depth_ = depth;
            std::vector<Entry> turned = viewed(prev_.entries);
            view_ = saved, view_depth_ = saved_depth;
            Camera from;
            if (scene_camera(turned, from)) {
                cut_ = {};
                cut_.on = true, cut_.start = vblanks_, cut_.from = from, cut_.from_depth = depth, cut_.to_depth = depth;
                log("gx: fake camera cut at VBlank %llu\n", (unsigned long long)vblanks_);
            }
        }
    }
    if (have_prev_) {
        if (probe) add_probe(prev_, scene);
        if (dump_at_vblank && scene.vblank >= dump_at_vblank) {
            dump(prev_, scene);
            dump_at_vblank = 0;
        }
        if (flushed && check && !scene.start.empty()) check_replay(scene);
        else if (flushed && interpolate && !scene.start.empty()) interpolate_scene(prev_, scene);
        else if (flushed && view_active() && !display_rate && !scene.start.empty()) replay_viewed(scene);
    }
    if (want_older()) {
        oldest_ = std::move(older_);
        older_to_oldest_ = std::move(prev_to_older_);
        older_ = std::move(prev_);
        have_older_ = have_prev_ && prev_flushed_;
    }
    prev_ = std::move(scene);
    have_prev_ = true;
    prev_flushed_ = flushed;
    if (want_older()) prev_to_older_ = have_older_ ? entry_map(older_.entries, prev_.entries) : std::vector<size_t>{};
}

// ---------------------------------------------------------------------------------------------------------------
// Replay

void Streams::replay(const Scene& scene, const std::vector<Entry>& entries) {
    const auto t0 = std::chrono::steady_clock::now();
    // Keep what the replay overwrites: the engine state, and the real scene in vertex/polygon RAM (it was built in
    // the bank the engine is no longer building in).
    save_state(g_, post_);
    real_bank_ = g_.CurRAMBank ? 0 : 1;
    melonDS::Vertex* vram = &g_.VertexRAM[real_bank_ ? 6144 : 0];
    melonDS::Polygon* pram = &g_.PolygonRAM[real_bank_ ? 2048 : 0];
    real_vertices_.assign(vram, vram + std::min<uint32_t>(scene.num_vertices, 6144));
    real_polygons_.assign(pram, pram + std::min<uint32_t>(scene.num_polygons, 2048));
    real_list_ = g_.RenderPolygonRAM;
    real_count_ = g_.RenderNumPolygons;

    // Run the commands from the scene's start, without the console seeing any of it, and swap the result in as the
    // VBlank after a flush does.
    load_state(g_, scene.start);
    g_.CmdFIFO.Clear();
    g_.CmdPIPE.Clear();
    g_.CmdStallQueue.Clear();
    g_.ExecParamCount = 0;
    melonDS::FfccGxReplaying = true;
    for (const Entry& e : entries) {
        CmdEntry c{};
        c.Command = e.op;
        c.Param = e.param;
        g_.CmdPIPE.Write(c);
        g_.ExecuteCommand();
    }
    g_.VBlank();
    melonDS::FfccGxReplaying = false;
    const std::array<melonDS::Polygon*, 2048> list = g_.RenderPolygonRAM;
    const uint32_t count = g_.RenderNumPolygons;

    load_state(g_, post_);
    g_.RenderPolygonRAM = list;
    g_.RenderNumPolygons = count;
    g_.RenderFrameIdentical = false;
    restore_pending_ = true;
    replay_ms_ += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

void Streams::restore_real() {
    std::copy(real_vertices_.begin(), real_vertices_.end(), &g_.VertexRAM[real_bank_ ? 6144 : 0]);
    std::copy(real_polygons_.begin(), real_polygons_.end(), &g_.PolygonRAM[real_bank_ ? 2048 : 0]);
    g_.RenderPolygonRAM = real_list_;
    g_.RenderNumPolygons = real_count_;
    g_.RenderFrameIdentical = false;  // render it again: the last frame showed the replayed list
}

void Streams::check_replay(const Scene& scene) {
    const uint64_t real = hash_render_list(g_);
    const bool identical = g_.RenderFrameIdentical;
    replay(scene, scene.entries);
    const uint64_t replayed = hash_render_list(g_);
    restore_real();
    restore_pending_ = false;
    g_.RenderFrameIdentical = identical;
    ++checked_;
    if (replayed != real) ++check_failed_;
}

// ---------------------------------------------------------------------------------------------------------------
// Interpolation

// Whether two consecutive scenes can be blended at all, whatever their commands. A game that shows 3D on both screens
// draws each screen's scene in turn and keeps the other with a display capture: consecutive scenes are then views for
// different screens (and a blended scene would be captured). And when the 3D moves to the other screen (Phantom
// Hourglass and Spirit Tracks move it between the screens) the scene before may belong to the other screen's view.
bool Streams::blendable(const Scene& a, const Scene& b) {
    return a.swap == b.swap && !a.capture && !b.capture;
}

void Streams::interpolate_scene(const Scene& prev, const Scene& scene) {
    // One frame of latency: this frame shows the time one frame before the new scene, between the two scenes. With
    // the game's usual two-frame step that is the midpoint. (A one-frame step is a catch-up after a late scene, and
    // long gaps are loading or pauses: those show the real scene.)
    const int gap = int(scene.vblank - prev.vblank);
    if (tracing() && (gap < 2 || gap > 4 || prev.swap != scene.swap))
        std::fprintf(trace_, "vb %llu: shown as it is: %s (gap %d)\n", (unsigned long long)vblanks_,
                     prev.swap != scene.swap ? "the other screen's scene" : gap < 2 ? "one frame after the last" : "a long gap",
                     gap);
    if (gap < 2 || gap > 4 || prev.swap != scene.swap) {
        if (view_active()) replay_viewed(scene);
        ++not_interpolated_;
        return;
    }
    if (!blendable(prev, scene)) {
        if (view_active()) replay_viewed(scene);
        ++not_interpolated_;
        ++held_;
        return;
    }
    std::vector<Entry> entries = scene.entries;
    std::vector<char> why;
    const bool continuous = !prev_to_older_.empty();  // (prev_ is `prev` here; older_ the scene before it)
    const Blend b = blend(prev.entries, scene.entries, entries, gap - 1, gap, tracing() ? &why : nullptr,
                          continuous ? &older_.entries : nullptr, continuous ? &prev_to_older_ : nullptr);
    if (tracing()) {
        std::fprintf(trace_, "vb %llu: blend %d/%d (gap %d): %zu params, %zu snapped%s, %s opcodes\n",
                     (unsigned long long)vblanks_, gap - 1, gap, gap, b.blended, b.snapped, b.cut ? ", CUT" : "",
                     same_opcodes(prev.entries, scene.entries) ? "same" : "different");
        // (Smoothness needs the previous scene blended, and both two frames apart.)
        const bool steady = gap == 2 && trace_out_vblank_ == prev.vblank && prev.vblank - older_vblank_ == 2;
        std::vector<double> this_out;
        if (!b.cut)
            std::fputs(trace_blend(prev.entries, scene.entries, entries, double(gap - 1) / gap, why, 2,
                                   steady ? &trace_out_ : nullptr, &this_out).c_str(), trace_);
        if (b.cut || b.blended == 0) {
            std::fprintf(trace_, "vb %llu: shown as it is: %s\n", (unsigned long long)vblanks_, b.cut ? "camera cut" : "nothing moved");
            trace_out_vblank_ = 0;
        } else {
            trace_out_ = std::move(this_out);
            trace_out_vblank_ = scene.vblank;
        }
        older_vblank_ = prev.vblank;
    }
    cuts_ += b.cut;
    snapped_ += int(b.snapped);
    if (b.blended == 0) {
        if (view_active()) replay_viewed(scene);
        ++not_interpolated_;
        return;
    }
    replay(scene, viewed(entries));
    ++interpolated_;
    // This frame's sprites, which the game writes after this VBlank, at the same moment (Streams::oam_hook).
    if (prev.has_oam) {
        oam_from_ = prev.oam;
        oam_num_ = gap - 1;
        oam_den_ = gap;
    }
}

uint32_t Streams::render_between(double x, const std::function<uint32_t()>& render) {
    // The render list is the latest scene until the next flush (the game builds the next one in the other bank).
    if (!have_prev_ || !prev_flushed_ || restore_pending_) return 0;
    const bool identical = g_.RenderFrameIdentical;
    between_x_ = std::clamp(x, 0.0, 1.0);
    const double since = double(vblanks_ - prev_.vblank) + std::clamp(x, 0.0, 1.0);
    const int gap = have_older_ ? int(prev_.vblank - older_.vblank) : 0;
    uint32_t out = 0;
    if (gap >= 2 && gap <= 4 && since < gap && !prev_.start.empty() && blendable(older_, prev_)) {
        constexpr int kDen = 1 << 12;
        std::vector<Entry> entries = prev_.entries;
        std::vector<char> why;
        const bool continuous = !older_to_oldest_.empty();
        const Blend b = blend(older_.entries, prev_.entries, entries, int(since / gap * kDen), kDen, tracing() ? &why : nullptr,
                              continuous ? &oldest_.entries : nullptr, continuous ? &older_to_oldest_ : nullptr);
        if (tracing()) {
            std::fprintf(trace_, "vb %llu x %.2f: between, t %.3f (gap %d): %zu params, %zu snapped%s\n",
                         (unsigned long long)vblanks_, x, since / gap, gap, b.blended, b.snapped, b.cut ? ", CUT" : "");
            if (!b.cut)
                std::fputs(trace_blend(older_.entries, prev_.entries, entries, double(int(since / gap * kDen)) / kDen, why, 2).c_str(), trace_);
        }
        if (!b.cut && b.blended) {
            replay(prev_, viewed(entries));
            // The sprites with it: from the older scene's to the ones on screen now (the latest scene's).
            between_oam_on_ = older_.has_oam;
            if (between_oam_on_) {
                sprites_moved_ += blend_oam(older_.oam.data(), reinterpret_cast<const uint16_t*>(g_.GPU.OAM), between_oam_.data(),
                          int(since / gap * kDen), kDen);
                if (tracing())
                    trace_sprites("between", older_.oam.data(), reinterpret_cast<const uint16_t*>(g_.GPU.OAM), between_oam_.data());
            }
            out = render();
            between_oam_on_ = false;
            restore_real();
            restore_pending_ = false;
            ++interpolated_;
            g_.RenderFrameIdentical = identical;
            return out;
        }
    }
    // Nothing to blend (a cut, a long gap, or the scene fully shown): the latest scene as it is. From the frame after
    // it arrived, that is what the emulated frame shows (the DS composites the 3D rendered during the frame before).
    if (view_active() && !prev_.start.empty()) {  // (from a view of our own: replayed)
        replay_viewed(prev_);
        out = render();
        restore_real();
        restore_pending_ = false;
        g_.RenderFrameIdentical = identical;
        return out;
    }
    if (vblanks_ > prev_.vblank) return 0;
    g_.RenderFrameIdentical = false;
    out = render();
    g_.RenderFrameIdentical = identical;
    return out;
}

// ---------------------------------------------------------------------------------------------------------------
// A view of our own

void Streams::set_view(const View& v) {
    if (v.on() && !view_.on()) {
        // Turned on: turn about what is in the middle of the picture now.
        view_depth_ = have_prev_ ? middle_depth_of(prev_.entries) : std::nan("");
        if (std::isnan(view_depth_)) view_depth_ = -12;
        log("view: on, turning about the point %.1f units ahead\n", -view_depth_);
    } else if (!v.on() && view_.on()) {
        log("view: the game's own\n");
    }
    view_ = v;
}

void Streams::check_cut(const Scene& prev, const Scene& scene) {
    if (prev.swap != scene.swap || !camera_cut(prev.entries, scene.entries)) return;
    const double place = same_place(prev.entries, scene.entries);
    Camera from, to;
    if (place < 0.15 || !scene_camera(prev.entries, from) || !scene_camera(scene.entries, to)) {
        if (tracing())
            std::fprintf(trace_, "vb %llu: camera cut, not smoothed (%.0f%% of the objects in the same place)\n",
                         (unsigned long long)vblanks_, place * 100);
        log("gx: camera cut at VBlank %llu, not smoothed (%.0f%% of the objects in the same place)\n",
            (unsigned long long)vblanks_, place * 100);
        cut_.on = false;
        return;
    }
    double from_depth = middle_depth_of(prev.entries), to_depth = middle_depth_of(scene.entries);
    if (std::isnan(from_depth)) from_depth = -12;
    if (std::isnan(to_depth)) to_depth = from_depth;
    // (A cut during a transition: from where that one is now.)
    if (cut_.on) from = cut_.last, from_depth = cut_.last_depth;
    cut_.on = true;
    cut_.start = vblanks_;
    cut_.from = from;
    cut_.from_depth = from_depth;
    cut_.to_depth = to_depth;
    log("gx: camera cut at VBlank %llu smoothed (%.0f%% of the objects in the same place)\n",
        (unsigned long long)vblanks_, place * 100);
    if (tracing())
        std::fprintf(trace_, "vb %llu: camera cut smoothed (%.0f%% of the objects in the same place)\n",
                     (unsigned long long)vblanks_, place * 100);
}

double Streams::cut_progress() const {
    const double f = double(vblanks_ - cut_.start) + (display_rate ? between_x_ : 0.0);
    return std::clamp(f / kCutFrames, 0.0, 1.0);
}

std::vector<Entry> Streams::viewed(const std::vector<Entry>& e) {
    std::vector<Entry> out = e;
    if (cut_.on) {
        const double s = cut_progress();
        Camera game;
        if (s >= 1 || !scene_camera(e, game)) {
            cut_.on = false;
        } else {
            const double ease = s * s * (3 - 2 * s);  // (smoothstep: starts and ends gently)
            const Camera want = camera_between(cut_.from, cut_.from_depth, game, cut_.to_depth, ease);
            cut_.last = want;
            cut_.last_depth = cut_.from_depth + (cut_.to_depth - cut_.from_depth) * ease;
            double rot[3][3], move[3];
            view_from(game, want, rot, move);
            apply_view(out, rot, move);
        }
    }
    if (!view_.on()) return out;
    const double k = 3.14159265358979323846 / 180;
    const double cy = std::cos(view_.yaw * k), sy = std::sin(view_.yaw * k);
    const double cp = std::cos(view_.pitch * k), sp = std::sin(view_.pitch * k);
    // Row vectors: yaw about the view's y axis, then pitch about its x axis.
    const double ry[3][3] = {{cy, 0, -sy}, {0, 1, 0}, {sy, 0, cy}};
    const double rx[3][3] = {{1, 0, 0}, {0, cp, sp}, {0, -sp, cp}};
    double rot[3][3] = {};
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            for (int m = 0; m < 3; m++) rot[i][j] += ry[i][m] * rx[m][j];
    // About the point looked at, p = (0, 0, depth): v' = (v - p) rot + p + offset.
    const double p[3] = {0, 0, view_depth_};
    double move[3] = {view_.x, view_.y, view_.dolly};
    for (int c = 0; c < 3; c++) {
        move[c] += p[c];
        for (int m = 0; m < 3; m++) move[c] -= p[m] * rot[m][c];
    }
    apply_view(out, rot, move);
    return out;
}

// ---------------------------------------------------------------------------------------------------------------
// Sprites

int blend_oam(const uint16_t* old, const uint16_t* now, uint16_t* out, int num, int den) {
    std::memcpy(out, now, 1024);
    if (den <= 0 || num >= den) return 0;
    int moved = 0;
    struct Sprite {
        int x = 0, y = 0, group = -1;
        uint64_t key = 0;
        bool on = false;
    };
    const auto decode = [](const uint16_t* o, int i) {
        Sprite s;
        const uint16_t a0 = o[i * 4], a1 = o[i * 4 + 1], a2 = o[i * 4 + 2];
        const bool affine = (a0 & 0x100) != 0;
        s.on = affine || !(a0 & 0x200);
        if (affine) s.group = (a1 >> 9) & 31;
        s.y = a0 & 0xFF;
        if (s.y >= 192) s.y -= 256;
        s.x = a1 & 0x1FF;
        if (s.x >= 256) s.x -= 512;
        // Shape, colours, mode and the rest of attribute 0; the size (and flips); the tile, priority and palette.
        s.key = uint64_t(a0 & 0xFF00) << 32 | uint64_t(a1 & (affine ? 0xC000 : 0xF000)) << 16 | a2;
        return s;
    };
    std::array<Sprite, 128> a, b;
    for (int i = 0; i < 128; i++) a[size_t(i)] = decode(old, i), b[size_t(i)] = decode(now, i);
    constexpr int kFar = 48;
    std::array<bool, 128> used{};
    std::array<bool, 32> group_done{};
    const auto back = [&](int from, int to) { return to + (from - to) * (den - num) / den; };
    for (int j = 0; j < 128; j++) {
        const Sprite& s = b[size_t(j)];
        if (!s.on) continue;
        const auto dist = [&](const Sprite& o) { return std::max(std::abs(o.x - s.x), std::abs(o.y - s.y)); };
        int match = -1;
        if (a[size_t(j)].on && !used[size_t(j)] && a[size_t(j)].key == s.key && dist(a[size_t(j)]) <= kFar) match = j;
        if (match < 0) {
            int best = kFar + 1;
            for (int i = 0; i < 128; i++)
                if (a[size_t(i)].on && !used[size_t(i)] && a[size_t(i)].key == s.key && dist(a[size_t(i)]) < best)
                    best = dist(a[size_t(i)]), match = i;
        }
        if (match < 0) continue;
        used[size_t(match)] = true;
        const Sprite& o = a[size_t(match)];
        const int x = back(o.x, s.x), y = back(o.y, s.y);
        moved += x != s.x || y != s.y;
        out[j * 4] = uint16_t((now[j * 4] & ~0xFF) | (y & 0xFF));
        out[j * 4 + 1] = uint16_t((now[j * 4 + 1] & ~0x1FF) | (x & 0x1FF));
        // An affine sprite's matrix (4 parameters, 8.8, in the fourth word of four slots), if it moved a little.
        if (s.group >= 0 && o.group >= 0 && !group_done[size_t(s.group)]) {
            group_done[size_t(s.group)] = true;
            for (int m = 0; m < 4; m++) {
                const int from = int16_t(old[(o.group * 4 + m) * 4 + 3]), to = int16_t(now[(s.group * 4 + m) * 4 + 3]);
                if (std::abs(from - to) < 0x100) out[(s.group * 4 + m) * 4 + 3] = uint16_t(back(from, to));
            }
        }
    }
    return moved;
}

// ---------------------------------------------------------------------------------------------------------------
// Statistics

void Streams::add_probe(const Scene& a_scene, const Scene& scene) {
    ++scenes_;
    entries_ += scene.entries.size();
    for (const Entry& e : scene.entries) {
        matrix_params_ += is_matrix_param_op(e.op);
        vertex_params_ += is_vertex_op(e.op);
    }
    const auto& a = a_scene.entries;
    const auto& b = scene.entries;
    if (same_opcodes(a_scene.entries, scene.entries)) {
        ++identical_;
        pattern_ += '=';
        uint32_t mode = 0;
        for (size_t i = 0; i < b.size(); i++) {
            if (b[i].op == 0x10) mode = b[i].param & 3;
            same_matrix_ += is_matrix_param_op(b[i].op);
            same_vertex_ += is_vertex_op(b[i].op);
            if (a[i].param == b[i].param) continue;
            if (is_matrix_param_op(b[i].op)) {
                ++diff_matrix_;
                diff_projection_ += mode == 0;
            } else if (is_vertex_op(b[i].op)) {
                ++diff_vertex_;
            } else {
                ++diff_other_;
            }
        }
    } else {
        const std::vector<Chunk> ca = chunks(a_scene.entries), cb = chunks(scene.entries);
        size_t matched = 0;
        for (const auto& [i, j] : align(ca, cb)) matched += cb[j].entries;
        chunk_entries_ += b.size();
        chunk_matched_ += matched;
        const size_t tenth = b.empty() ? 0 : std::min<size_t>(matched * 10 / b.size(), 9);
        pattern_ += char('0' + tenth);
    }
}

// One command per line, with the matrix mode and the parameters that differ from the previous scene marked.
void Streams::dump(const Scene& prev, const Scene& scene) {
    FILE* f = std::fopen("gx_scene.txt", "w");
    if (!f) return;
    const bool same = same_opcodes(prev.entries, scene.entries);
    std::fprintf(f, "# scene at VBlank %llu (previous at %llu), %zu entries, %s opcodes as the previous\n",
                 (unsigned long long)scene.vblank, (unsigned long long)prev.vblank, scene.entries.size(),
                 same ? "same" : "different");
    uint32_t mode = 0;
    for (size_t i = 0; i < scene.entries.size();) {
        const uint8_t op = scene.entries[i].op;
        if (op == 0x10) mode = scene.entries[i].param & 3;
        const size_t n = std::min<size_t>(entry_count(op), scene.entries.size() - i);
        std::fprintf(f, "%6zu m%u %02x", i, mode, op);
        for (size_t k = 0; k < n; k++) {
            const uint32_t p = scene.entries[i + k].param;
            const bool changed = same && prev.entries[i + k].param != p;
            std::fprintf(f, " %s%08x", changed ? "*" : "", p);
        }
        std::fprintf(f, "\n");
        i += n;
    }
    std::fclose(f);
    log("gx: wrote gx_scene.txt (VBlank %llu)\n", (unsigned long long)scene.vblank);
}

void Streams::report(uint64_t frame) {
    if (frame % 60) return;
    const auto pct = [](uint64_t a, uint64_t b) { return b ? 100.0 * double(a) / double(b) : 0.0; };
    if (probe) {
        const double s = scenes_ ? double(scenes_) : 1.0;
        log("gx-probe: frame %llu: scenes %d, same opcodes as the previous %d, others chunk-matched %.0f%%; per scene "
            "%.0f entries (%.0f matrix, %.0f vertex); changed params: %.0f%% matrix (%llu projection), %.0f%% vertex, "
            "%llu other  %s\n",
            (unsigned long long)frame, scenes_, identical_, pct(chunk_matched_, chunk_entries_), double(entries_) / s,
            double(matrix_params_) / s, double(vertex_params_) / s, pct(diff_matrix_, same_matrix_),
            (unsigned long long)diff_projection_, pct(diff_vertex_, same_vertex_), (unsigned long long)diff_other_,
            pattern_.c_str());
    }
    if (check)
        log("gx-check: frame %llu: replayed %d scenes, %d differ from the real polygon list, %.2f ms per replay\n",
            (unsigned long long)frame, checked_, check_failed_, checked_ ? replay_ms_ / checked_ : 0.0);
    if ((interpolate || display_rate) && probe)
        log("gx-interp: frame %llu: interpolated %d scenes, %d not (%d camera or projection cuts, %d held for a display "
            "capture or a screen swap), %d matrices snapped, %d sprites moved, %.2f ms per replay\n",
            (unsigned long long)frame, interpolated_, not_interpolated_, cuts_, held_, snapped_, sprites_moved_,
            interpolated_ ? replay_ms_ / interpolated_ : 0.0);
    pattern_.clear();
    scenes_ = identical_ = checked_ = check_failed_ = interpolated_ = not_interpolated_ = cuts_ = snapped_ = held_ = 0;
    sprites_moved_ = 0;
    entries_ = matrix_params_ = vertex_params_ = diff_matrix_ = diff_vertex_ = diff_other_ = diff_projection_ = 0;
    chunk_entries_ = chunk_matched_ = same_matrix_ = same_vertex_ = 0;
    replay_ms_ = 0;
}

}  // namespace ntr::gx
