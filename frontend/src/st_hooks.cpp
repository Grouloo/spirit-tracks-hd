// Spirit Tracks's hooks (frontend/config/<code>/hooks.txt): the NitroSDK routines the runtime replaces, and DS Protect.
#include "st_hooks.hpp"
#include "st_text.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "ntr/nitro.h"
#include "ntr/recomp.h"
#include "st_stick.hpp"
#include "st_train.hpp"

namespace {
// BKIE (USA). The decomp (zeldaret/st) leaves the NitroSDK ones unnamed (OS_func_00nn); each was matched to Phantom
// Hourglass's (same SDK): the same sizes in the same order, and the same literals (ST-PORT.md, "Addresses").
// BKIP (Europe, Revision 0 and 1): the same symbols in the decomp's config/eur and config/eur1 (main's bss sits 0x20
// higher; overlay 0 differs between the two revisions). Mapped by name, not tested on a European ROM yet.
using st::Addresses;
constexpr Addresses kUsa = {0x027E0198, 0x01FFBDC8, 0x0204AEFC, 0x0204C38C, 0x0204AEDC, 0x02078678, 0x020764A0,
                         0x020BE554, 0x02088964, 0x020BCF60, 0x0218321C, 0x02070128, 0x01FFD43C, 0x02014230};
constexpr Addresses kEur = {0x027E0198, 0x01FFBDC8, 0x0204AF1C, 0x0204C3AC, 0x0204AEFC, 0x02078698, 0x020764C0,
                         0x020BE574, 0x02088984, 0x020BCF80, 0x0218323C, 0x02070148, 0x01FFD43C, 0x02014230};
constexpr Addresses kEur1 = {0x027E0198, 0x01FFBDC8, 0x0204AF1C, 0x0204C3AC, 0x0204AEFC, 0x020786CC, 0x020764F4,
                          0x020BE5B4, 0x020889D0, 0x020BCFC0, 0x0218343C, 0x0207017C, 0x01FFD43C, 0x02014230};
const Addresses* A = &kUsa;
}  // namespace

// Main 0x02022BCC: MTX_PerspectiveW (G3i_PerspectiveW_; r2 = the aspect ratio, 4.12, the DS's 4:3 0x1555), `before`.
// It builds a projection into the game's memory (the camera's at + 0x88), which the game also uses to turn a touch into
// a point in the world (drawing a path for Zelda, tapping things). So the game's copy stays 4:3, and the widened one
// goes to the geometry engine only (st_load_mtx44, below): a wide copy here drew right but put touches up to 1.75 times
// too far out to the sides at 21:9.
extern "C" int ffcc_wide_scene;
extern "C" int ffcc_wide_block;
namespace {
std::atomic<uint32_t> g_aspect{0x1555};
}
extern "C" void st_perspective_aspect(NtrCpu*) {}

// Main 0x020249EC: G3_LoadMtx44 (r0 = the matrix), `instead`: the game's command 0x16 (MTX_LOAD_4x4) and the matrix's
// 16 words, written to the geometry FIFO (0x04000400), as the function itself does. A perspective matrix (_33 = 0,
// _23 < 0, nothing off the diagonal in the first two rows) whose aspect (_11 / _00) is one of ours (4:3 to 21:9) is sent
// with the aspect chosen now instead, and its scene marked wide; the game's own copy is left at, or put back to, 4:3
// (a save state from before kept a widened one). Spirit Tracks loads its camera's projection this way every frame and
// builds it only when the field of view changes, so a widescreen change shows at once.
void st_train_tick(NtrCpu* c);  // (below)
extern "C" int st_load_mtx44(NtrCpu* c) {
    st_train_tick(c);  // (once a frame, also on the train)
    const uint32_t m = c->r[0];
    if (ntr_rd32(c, m + 0x3C) != 0) return 0;                                // _33: not a perspective projection
    if (int32_t(ntr_rd32(c, m + 0x2C)) >= 0) return 0;                       // _23
    const int32_t m00 = int32_t(ntr_rd32(c, m + 0x00)), m11 = int32_t(ntr_rd32(c, m + 0x14));
    if (m00 <= 0 || m11 <= 0) return 0;
    if (ntr_rd32(c, m + 0x04) | ntr_rd32(c, m + 0x08) | ntr_rd32(c, m + 0x10) | ntr_rd32(c, m + 0x18)) return 0;
    const int64_t now = int64_t(m11) * 4096 / m00;                           // the matrix's aspect, 4.12
    if (now < 0x1500 || now > 0x2800) return 0;                              // (not one of ours: leave it)
    if (std::llabs(now - 0x1555) > 8) ntr_wr32(c, m + 0x00, uint32_t(int64_t(m11) * 4096 / 0x1555));  // the game's: 4:3
    const uint32_t want = ffcc_wide_block == 0 ? g_aspect.load(std::memory_order_relaxed) : 0x1555u;
    if (want == 0x1555u) return 0;                                           // (4:3: the game's own load)
    ntr_wr32(c, 0x04000400u, 0x16u);                                         // MTX_LOAD_4x4
    for (uint32_t i = 0; i < 16; i++)
        ntr_wr32(c, 0x04000400u, i == 0 ? uint32_t(int64_t(m11) * 4096 / int64_t(want)) : ntr_rd32(c, m + i * 4));
    ffcc_wide_scene = 8;
    return 1;
}

// Overlay 0 0x020764A0 (func_ov000_020764c0), `before`: the camera builds its view planes, which decide which actors
// are drawn, from its field of view and the DS's shape: one pair of planes is the other scaled by 3/4 (192 / 256), a
// value the function computes once into a table, with its square (two "done" bits guard them). In widescreen NPCs,
// grass and signs then popped in and out at the sides. Here the table holds the picture's own 1 / aspect (and its
// square) and the "done" bits are set, so the planes take in the whole wide picture; back in 4:3, the DS's 3/4. The
// table and the bits are found in the function's literal pool (+0x1C8, +0x1CC; the same function in every release).
extern "C" void st_camera_planes(NtrCpu* c) {
    const uint32_t fn = A->camera_planes;
    const uint32_t guards = ntr_rd32(c, fn + 0x1C8), table = ntr_rd32(c, fn + 0x1CC);
    if (guards - 0x02000000u >= 0x400000u || table - 0x02000000u >= 0x400000u) return;  // (not the expected code)
    const uint32_t aspect = ffcc_wide_block == 0 ? g_aspect.load(std::memory_order_relaxed) : 0x1555u;
    const uint32_t inv = uint32_t((4096u * 4096u + aspect / 2) / aspect);  // 4.12: 0x0C00 at 4:3
    if (ntr_rd32(c, table + 4) != inv) {
        ntr_wr32(c, table + 4, inv);
        ntr_wr32(c, table + 0, (inv * inv + 0x800u) >> 12);
    }
    ntr_wr32(c, guards + 12, ntr_rd32(c, guards + 12) | 1u);
    ntr_wr32(c, guards + 8, ntr_rd32(c, guards + 8) | 1u);
}

// The native D-pad controls (st_pad.cpp).
extern "C" int st_pad_move(NtrCpu* c);
extern "C" int st_pad_action(NtrCpu* c);
extern "C" int st_pad_a_hold(NtrCpu* c);
extern "C" void st_pad_a_tap(NtrCpu* c);
extern "C" void st_pad_roll(NtrCpu* c);
extern "C" int st_pad_by(NtrCpu* c);
extern "C" void st_pad_keys_right(NtrCpu* c);
extern "C" void st_pad_keys_down(NtrCpu* c);
extern "C" void st_pad_keys_select(NtrCpu* c);
extern "C" void st_pad_keys_left(NtrCpu* c);

// ITCM 0x01FFBD70: OS_IrqHandler.
extern "C" void st_os_irq_handler(NtrCpu* c) { ntr::nitro::irq_handler(c, A->os_irq_table, A->os_irq_handler_thread_switch); }

// DS Protect (overlay 1): its checks are encrypted in the ROM and decrypted only while they run, so their recompiled
// code would be noise. The game calls them through the DSProt_* wrappers, which these replace with the answers of a
// genuine cartridge. DSProt_Detect<X>(callback): nothing detected, returns 0 and never calls the callback.
extern "C" void st_dsprot_detect(NtrCpu* c) { c->r[0] = 0; }
// DSProt_DetectNot<X>(callback): "not X" holds, so the callback (if any) is called and the result is 1.
extern "C" void st_dsprot_detect_not(NtrCpu* c) {
    const uint32_t callback = c->r[0];
    if (callback) ntr_call(c, callback);
    c->r[0] = 1;
}

namespace st {

const Addresses& addresses() { return *A; }

bool select_release(const std::string& game_code, int revision) {
    if (game_code == "BKIE") A = &kUsa;
    else if (game_code == "BKIP" && revision == 0) A = &kEur;
    else if (game_code == "BKIP" && revision == 1) A = &kEur1;
    else return false;
    return true;
}

void* find_hook(const char* name) {
    static const struct {
        const char* name;
        void* fn;
    } kHooks[] = {
        {"st_os_irq_handler", reinterpret_cast<void*>(&st_os_irq_handler)},
        {"st_perspective_aspect", reinterpret_cast<void*>(&st_perspective_aspect)},
        {"st_load_mtx44", reinterpret_cast<void*>(&st_load_mtx44)},
        {"st_camera_planes", reinterpret_cast<void*>(&st_camera_planes)},
        {"st_dsprot_detect", reinterpret_cast<void*>(&st_dsprot_detect)},
        {"st_dsprot_detect_not", reinterpret_cast<void*>(&st_dsprot_detect_not)},
        {"st_stick_move", reinterpret_cast<void*>(&st_stick_move)},
        {"st_pad_move", reinterpret_cast<void*>(&st_pad_move)},
        {"st_pad_action", reinterpret_cast<void*>(&st_pad_action)},
        {"st_pad_a_hold", reinterpret_cast<void*>(&st_pad_a_hold)},
        {"st_pad_a_tap", reinterpret_cast<void*>(&st_pad_a_tap)},
        {"st_pad_roll", reinterpret_cast<void*>(&st_pad_roll)},
        {"st_pad_by", reinterpret_cast<void*>(&st_pad_by)},
        {"st_pad_keys_right", reinterpret_cast<void*>(&st_pad_keys_right)},
        {"st_pad_keys_down", reinterpret_cast<void*>(&st_pad_keys_down)},
        {"st_pad_keys_select", reinterpret_cast<void*>(&st_pad_keys_select)},
        {"st_pad_keys_left", reinterpret_cast<void*>(&st_pad_keys_left)},
        {"ntr_nitro_save_context", reinterpret_cast<void*>(&ntr_nitro_save_context)},
        {"ntr_nitro_load_context", reinterpret_cast<void*>(&ntr_nitro_load_context)},
        {"ntr_nitro_init_context", reinterpret_cast<void*>(&ntr_nitro_init_context)},
        {"st_text_obj_init", reinterpret_cast<void*>(&st_text_obj_init)},
        {"st_text_obj_deinit", reinterpret_cast<void*>(&st_text_obj_deinit)},
        {"st_text_clear", reinterpret_cast<void*>(&st_text_clear)},
        {"st_text_obj_clear", reinterpret_cast<void*>(&st_text_obj_clear)},
        {"st_text_clear_area", reinterpret_cast<void*>(&st_text_clear_area)},
        {"st_text_draw_char", reinterpret_cast<void*>(&st_text_draw_char)},
        {"st_text_obj_draw", reinterpret_cast<void*>(&st_text_obj_draw)},
        {"st_text_oam_flush", reinterpret_cast<void*>(&st_text_oam_flush)},
    };
    for (const auto& h : kHooks)
        if (std::strcmp(h.name, name) == 0) return h.fn;
    return nullptr;
}

void set_wide_extra(int extra) {
    g_aspect = extra > 0 ? uint32_t(((256 + 2 * extra) * 4096 + 96) / 192) : 0x1555u;
}

}  // namespace st

// The train's gamepad controls (st_train.hpp), from the OAM flush's hook (st_text.cpp) and G3_LoadMtx44's: at least
// once a frame. Europe revision 0 only (the object's state addresses are that release's).
namespace {
// Its first word is a pointer to the lever's state (0x02138F9C at slow speed, 0x02138F8C in neutral, 0x02138FAC then
// 0x02138F5C as the train comes to a stop: one per state, in a table).
constexpr uint32_t kTrainControlsState = 0x02138F00, kTrainControlsStateEnd = 0x02139000;
constexpr uint32_t kHeapUsed = 0x5544;  // NitroSDK's expanded heap: a used block's header ('UD'), 0x10 before it
constexpr uint32_t kNotch = 0x1FC;      // the gear lever: 3 full speed, 2 slow, 1 neutral, 0 reverse
std::array<uint32_t, 8> g_trains{};     // the train controls objects (live, and dead copies), while on the train
int g_train_count = 0;
int g_train_scan = 0;
uint32_t g_train_vblank = 0;

// The game's own test, UnkStruct_027e09a4::IsTrain (ITCM 0x01FFD3D8), done with reads: the current course's entry
// (UnkStruct_027e09a0::GetCourseEntry: *(*(*0x027E09A0) + course * 4), course = **0x027E09A4), and its type (+ 0x10)
// in the table at 0x020B21C4 is 30 on the train. (Off the train the controls object can still be in memory: the game
// drops its heaps whole when the scene changes, so the object alone does not say the train is on.)
bool on_train(NtrCpu* c) {
    const auto ram = [](uint32_t p) { return p - 0x02000000u < 0x400000u; };
    const uint32_t self = ntr_rd32(c, 0x027E09A4), courses = ntr_rd32(c, 0x027E09A0);
    if (!ram(self) || !ram(courses)) return false;
    const uint32_t table = ntr_rd32(c, courses);
    if (!ram(table)) return false;
    const uint32_t course = ntr_rd32(c, self);
    if (course > 0x1000) return false;
    const uint32_t entry = ntr_rd32(c, table + course * 4);
    if (!ram(entry)) return false;
    const uint32_t type = ntr_rd32(c, entry + 0x10);
    return type < 0x100 && ntr_rd32(c, 0x020B21C4 + type * 4) == 0x1E;
}

bool is_train_controls(NtrCpu* c, uint32_t obj) {
    const uint32_t state = ntr_rd32(c, obj);
    return state >= kTrainControlsState && state < kTrainControlsStateEnd && ntr_rd32(c, obj - 0x10) == kHeapUsed &&
           ntr_rd32(c, obj + kNotch) <= 3;
}
}  // namespace

void st_train_tick(NtrCpu* c) {
    if (A != &kEur) return;
    if (!on_train(c)) {
        g_train_count = 0;
        g_train_scan = 60;  // (the first frame on the train looks at once)
        st::train::active = false;
        return;
    }
    // Every object that looks like the controls: dead copies from an earlier trip (or the title's demo) can still be
    // in memory, whole, and the first one found was not always the live one. A notch is written to each (a dead copy
    // is nobody's). Looked for again about once a second while on the train, as the live one can come later.
    int kept = 0;
    for (int i = 0; i < g_train_count; i++)
        if (is_train_controls(c, g_trains[size_t(i)])) g_trains[size_t(kept++)] = g_trains[size_t(i)];
    g_train_count = kept;
    if (++g_train_scan >= 60 || g_train_count == 0) {
        if (g_train_scan >= 60 || g_train_scan % 15 == 0) {
            g_train_scan = 0;
            g_train_count = 0;
            for (uint32_t a = 0x020C0010; a < 0x02400000 && g_train_count < int(g_trains.size()); a += 4)
                if (ntr_rd32(c, a) - kTrainControlsState < kTrainControlsStateEnd - kTrainControlsState &&
                    is_train_controls(c, a))
                    g_trains[size_t(g_train_count++)] = a;
        }
    }
    st::train::active = g_train_count > 0;
    if (!g_train_count) return;
    // Once per game frame (the projection may be loaded more than once in one): the buttons pressed in it.
    const uint32_t vblank = ntr_rd32(c, 0x027FFC3C);
    if (vblank == g_train_vblank) return;
    g_train_vblank = vblank;
    const uint32_t in = ntr_rd32(c, A->input_ptr);
    if (in - 0x02000000u >= 0x400000u) return;
    const uint32_t pressed = ntr_rd16(c, in + 0x122);
    constexpr uint32_t kA = 0x001, kB = 0x002, kY = 0x800;  // (the DS's: on an Xbox pad B, A and X)
    const int step = ((pressed & kB) ? 1 : 0) - ((pressed & kY) ? 1 : 0);
    for (int i = 0; step && i < g_train_count; i++) {
        const uint32_t obj = g_trains[size_t(i)];
        const int notch = int(ntr_rd32(c, obj + kNotch));
        const int want = std::clamp(notch + step, 0, 3);
        if (want != notch) ntr_wr32(c, obj + kNotch, uint32_t(want));
    }
    if (pressed & kA) st::train::whistle = true;
}
