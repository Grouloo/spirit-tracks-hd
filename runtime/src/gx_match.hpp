// Matching and blending GX command streams (frame interpolation, see gx_stream.hpp). No melonDS dependency, so it is
// unit tested on its own (tests/test_gx.cpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace ntr::gx {

// One GX command FIFO entry. A command with n parameters takes n entries (at least one), all with its opcode.
struct Entry {
    uint8_t op;
    uint32_t param;
};

// Parameters each GX command takes (0 for unknown opcodes).
int param_count(uint8_t op);
inline int entry_count(uint8_t op) { return param_count(op) > 1 ? param_count(op) : 1; }
inline bool is_matrix_op(uint8_t op) { return op >= 0x10 && op <= 0x1C; }
// Commands that load or multiply a matrix with parameters from the stream (what interpolation blends).
inline bool is_matrix_param_op(uint8_t op) { return op >= 0x16 && op <= 0x1C; }
// Vertex data: colour, normal, texture coordinates, positions.
inline bool is_vertex_op(uint8_t op) { return op >= 0x20 && op <= 0x28; }

bool same_opcodes(const std::vector<Entry>& a, const std::vector<Entry>& b);

// A run of commands drawn with one matrix setup: it starts where the stream sets the matrix mode or loads or restores
// a matrix after something that was not matrix work. Its key covers the opcodes and the polygon/texture attributes
// (not the alpha or polygon ID, which change as an object fades or as others come and go before it), so the same
// object drawn in two scenes gets the same key even when its matrices (or vertices) moved.
struct Chunk {
    uint64_t key = 0;
    uint64_t shape = 0;  // the key without the textures and palettes: the same object with another texture
    size_t first = 0, entries = 0;
};
std::vector<Chunk> chunks(const std::vector<Entry>& e);

// Chunks of `a` and `b` that line up: the longest common subsequence of their keys (weighted by size), as pairs of
// indices. Empty when the scenes are too large to align.
std::vector<std::pair<size_t, size_t>> align(const std::vector<Chunk>& a, const std::vector<Chunk>& b);

// The chunks blended: the aligned ones of the same size, and between two of them, chunks of the same shape and size in
// order (an object whose texture or palette changed between the scenes: Link blinking), which
// were otherwise drawn as in the new scene, a scene ahead of the rest.
std::vector<std::pair<size_t, size_t>> matched_chunks(const std::vector<Chunk>& a, const std::vector<Chunk>& b);

// The chunks of the streams `a` and `b` (chunks(a), chunks(b)) that are the same object, whatever order the game drew
// them in: each chunk is known by its model (its vertex data) and where it stands in the world (its first draw's
// origin, the scene's camera taken out). Chunks of the same shape, size and model closer than half a unit are paired,
// nearest first (a forest: the game hands each slot to another tree every scene as Link walks, and the trees, which
// stand still, are found again wherever they were drawn); the rest keep the pairing by order (matched_chunks, or the
// same index for the same opcodes). As pairs (a's chunk, b's chunk), in b's order.
// With `found` / `placed`: how many of b's chunks were found again by place, of how many with a place.
std::vector<std::pair<size_t, size_t>> chunk_pairs(const std::vector<Entry>& a, const std::vector<Entry>& b,
                                                   const std::vector<Chunk>& ca, const std::vector<Chunk>& cb,
                                                   size_t* found = nullptr, size_t* placed = nullptr);

// A camera as the DS loads it: a point p is drawn at p r + t.
struct Camera {
    double r[3][3] = {{1, 0, 0}, {0, 1, 0}, {0, 0, 1}};
    double t[3] = {0, 0, 0};
};
// The scene's camera (its first whole load in a position mode). False when it has none.
bool scene_camera(const std::vector<Entry>& e, Camera& c);
// Whether the camera jumped from `a` to `b` (a cut: blend does not blend across it).
bool camera_cut(const std::vector<Entry>& a, const std::vector<Entry>& b);
// The share of b's objects (chunks with a place) found again where they were in `a`, in the world (0 to 1): high when
// a cut stays in the same place, about 0 across a fade to somewhere else.
double same_place(const std::vector<Entry>& a, const std::vector<Entry>& b);
// A camera `s` (0 to 1) of the way from `a` to `b`, each turning about the point it looks at (straight ahead at view
// depth `depth_a` / `depth_b`): the rotation along the shortest arc, the point looked at and its depth in straight lines.
Camera camera_between(const Camera& a, double depth_a, const Camera& b, double depth_b, double s);
// The view-space transform that makes `game` into `want` (for apply_view: p game rot + move = p want).
void view_from(const Camera& game, const Camera& want, double rot[3][3], double move[3]);

// Blends the matrix parameters of `out` (a copy of `b`) back towards `a` by (den - num) / den, where the two streams
// match (the same opcodes, or aligned chunks). Object matrices (position mode) have their 3x3 part blended as a
// rotation along the shortest arc plus a linear scale/shear, and the camera as a turn about the axis it turned about
// (so the world does not shrink while it turns); everything else is blended element-wise. Matrix commands that jumped are left as they are in `b`; if the camera jumped, nothing is blended and
// `cut` is set.
struct Blend {
    size_t blended = 0;  // parameters changed (0: nothing to interpolate)
    size_t snapped = 0;  // matrix commands that jumped, left as they are in `b`
    bool cut = false;
};
// With `why` (debugging), it is sized as `b` and each matrix command's first entry gets how it was blended:
// 'C' the camera, 'c' a copy of it, 'W' in the world (blend_in_world), 'w' the same but jumped, 'L' as a rotation,
// 'E' element-wise, 'S' snapped, '=' unchanged, 'X' a camera that did not decompose; 0 where the streams do not match.
//
// With `older` (the scene before `a`) and `a_to_older` (entry_map(older, a)): an object that moves more than a unit
// at a speed more than a unit off the one it had from `older` to `a` is not blended either: the game gave its slot to
// another object (Link's village: as he walks, each slot of the forest is another tree every scene), which was drawn
// sliding between the two. Something really moving keeps its speed and is blended.
Blend blend(const std::vector<Entry>& a, const std::vector<Entry>& b, std::vector<Entry>& out, int num, int den,
            std::vector<char>* why = nullptr, const std::vector<Entry>* older = nullptr,
            const std::vector<size_t>* a_to_older = nullptr);

// A view of our own (testing the camera): every whole matrix loaded in a position mode (the camera, its copies,
// whatever the game made with the camera in it) is followed by the view-space affine transform `rot` (3x3, rows) and
// `move` (a point p is then drawn at (p M) rot + move). What is multiplied onto them follows; what the game draws in
// the view itself (an identity load: some particles) stays on the screen.
void apply_view(std::vector<Entry>& e, const double rot[3][3], const double move[3]);
// The view depth of what is drawn in the middle of the picture (the train, Link), or NaN.
double middle_depth_of(const std::vector<Entry>& e);

// Where each entry of `b` is in `a` (SIZE_MAX where nothing matches): the same index for the same opcodes, else
// through the matched chunks.
std::vector<size_t> entry_map(const std::vector<Entry>& a, const std::vector<Entry>& b);

// Debugging (ST_GX_TRACE): runs the matrix stacks of `a`, `b` and the blended `out` (a copy of `b`), projects the
// first vertex of every BEGIN_VTXS to the screen (256 x 192) in each, and reports in text the draws whose blended
// position is further than `threshold` pixels from where a straight line from `a` to `b` puts it at `t`, with the
// matrix commands that made their position matrix (and `why` for each), plus a one-line summary.
// Smoothness (60 fps, every scene two frames after the last, each shown blended halfway then as it is): with
// `prev_out`, where the previous blended frame drew each draw of `a` (x, y per entry index, NaN for none), each draw's
// four frames in a row (the previous blend, `a`, this blend, `b`) should take steps of the same size: a "smooth" line
// gives how far they are from it (the change in step, in screen pixels: 0.1 is a tenth of a pixel), and the draws
// worst at it. `this_out` gets where this blend drew each draw of `b`, for the next call.
std::string trace_blend(const std::vector<Entry>& a, const std::vector<Entry>& b, const std::vector<Entry>& out,
                        double t, const std::vector<char>& why, double threshold,
                        const std::vector<double>* prev_out = nullptr, std::vector<double>* this_out = nullptr);

}  // namespace ntr::gx
