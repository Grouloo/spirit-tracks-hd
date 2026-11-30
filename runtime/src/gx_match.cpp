#include "gx_match.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <string>

namespace ntr::gx {

int param_count(uint8_t op) {
    switch (op) {
    case 0x10: case 0x12: case 0x13: case 0x14: return 1;
    case 0x11: case 0x15: return 0;
    case 0x16: case 0x18: return 16;
    case 0x17: case 0x19: return 12;
    case 0x1A: return 9;
    case 0x1B: case 0x1C: return 3;
    case 0x20: case 0x21: case 0x22: return 1;
    case 0x23: return 2;
    case 0x24: case 0x25: case 0x26: case 0x27: case 0x28: case 0x29: case 0x2A: case 0x2B: return 1;
    case 0x30: case 0x31: case 0x32: case 0x33: return 1;
    case 0x34: return 32;
    case 0x40: return 1;
    case 0x41: return 0;
    case 0x50: case 0x60: return 1;
    case 0x70: return 3;
    case 0x71: return 2;
    case 0x72: return 1;
    default: return 0;
    }
}

std::vector<Chunk> chunks(const std::vector<Entry>& e) {
    std::vector<Chunk> out;
    uint8_t prev_op = 0;
    uint64_t h = 0, g = 0;
    for (size_t i = 0; i < e.size();) {
        const uint8_t op = e[i].op;
        const size_t n = std::min<size_t>(entry_count(op), e.size() - i);
        const bool starts = op == 0x10 || op == 0x12 || op == 0x14 || op == 0x15 || op == 0x16 || op == 0x17;
        if (out.empty() || (starts && !is_matrix_op(prev_op))) {
            out.push_back({0, 0, i, 0});
            h = g = 1469598103934665603ull;
        }
        const auto mix = [](uint64_t& x, uint64_t v) {
            x ^= v;
            x *= 1099511628211ull;
        };
        mix(h, op);
        if (op != 0x50) mix(g, op);  // (the last object, before the flush, has the same shape as the others)
        if (op == 0x10) mix(g, e[i].param);
        if (op == 0x10 || op == 0x2A || op == 0x2B) mix(h, e[i].param);
        if (op == 0x29) mix(h, e[i].param & 0xFFFF), mix(g, e[i].param & 0xFFFF);  // without the alpha and polygon ID
        out.back().key = h;
        out.back().shape = g;
        out.back().entries += n;
        prev_op = op;
        i += n;
    }
    return out;
}

std::vector<std::pair<size_t, size_t>> align(const std::vector<Chunk>& a, const std::vector<Chunk>& b) {
    const size_t n = a.size(), m = b.size();
    std::vector<std::pair<size_t, size_t>> out;
    if (n == 0 || m == 0 || n * m > 16'000'000) return out;
    std::vector<uint32_t> dp((n + 1) * (m + 1), 0);  // dp[i][j]: entries matched in a[i..], b[j..]
    const auto at = [&](size_t i, size_t j) -> uint32_t& { return dp[i * (m + 1) + j]; };
    for (size_t i = n; i-- > 0;)
        for (size_t j = m; j-- > 0;)
            at(i, j) = a[i].key == b[j].key ? at(i + 1, j + 1) + uint32_t(b[j].entries)
                                            : std::max(at(i + 1, j), at(i, j + 1));
    for (size_t i = 0, j = 0; i < n && j < m;) {
        if (a[i].key == b[j].key && at(i, j) == at(i + 1, j + 1) + b[j].entries) {
            out.push_back({i, j});
            ++i, ++j;
        } else if (at(i + 1, j) >= at(i, j + 1)) {
            ++i;
        } else {
            ++j;
        }
    }
    return out;
}
std::vector<std::pair<size_t, size_t>> matched_chunks(const std::vector<Chunk>& a, const std::vector<Chunk>& b) {
    std::vector<std::pair<size_t, size_t>> out;
    // Between aligned chunks a[i0..i1) and b[j0..j1): each of b's matched to the next of a's with its shape and size.
    const auto gap = [&](size_t i0, size_t i1, size_t j0, size_t j1) {
        size_t i = i0;
        for (size_t j = j0; j < j1 && i < i1; j++)
            for (size_t k = i; k < i1; k++)
                if (a[k].shape == b[j].shape && a[k].entries == b[j].entries) {
                    out.push_back({k, j});
                    i = k + 1;
                    break;
                }
    };
    size_t pi = 0, pj = 0;
    for (const auto& [i, j] : align(a, b)) {
        gap(pi, i, pj, j);
        if (a[i].entries == b[j].entries) out.push_back({i, j});
        pi = i + 1, pj = j + 1;
    }
    gap(pi, a.size(), pj, b.size());
    return out;
}

bool same_opcodes(const std::vector<Entry>& a, const std::vector<Entry>& b) {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](const Entry& x, const Entry& y) { return x.op == y.op; });
}

namespace {

// Matrix parameters are 1.19.12 fixed point. A matrix command whose parameters move further than this between two
// scenes jumped rather than moved (a camera cut, a teleport): it is not blended.
constexpr int32_t kJumpLinear = 0x800;         // 0.5 in a rotation/scale element
constexpr int32_t kJumpTranslation = 0x10000;  // 16 units
// An object (not the camera) that moves further than this in one scene jumped: the game moved it, or gave its slot
// to another object. Walking, Link moves some 0.4 units a scene; at 16 units, an object that jumped across the screen
// (an NPC catching up with Link, its shadow) was drawn halfway, where it never was.
constexpr int32_t kJumpObject = 0x4000;  // 4 units

// Whether the matrix command starting at a[ia] / b[ib] jumped. With `outside_3x3`, only the parameters outside its
// 3x3 part are checked (the translation, and the w column of a 4x4), for when that part is blended as a rotation.
bool jumped(const std::vector<Entry>& a, size_t ia, const std::vector<Entry>& b, size_t ib, bool outside_3x3 = false,
            int32_t translation_limit = kJumpTranslation) {
    const uint8_t op = b[ib].op;
    const int n = entry_count(op);
    for (int k = 0; k < n; k++) {
        const bool in_3x3 = (op == 0x16 || op == 0x18) ? k < 12 && k % 4 != 3 : (op >= 0x17 && op <= 0x1A) && k < 9;
        if (outside_3x3 && in_3x3) continue;
        const int64_t d = int64_t(int32_t(b[ib + k].param)) - int32_t(a[ia + k].param);
        // The translation row: the last three parameters of 4x4 (before w) and 4x3 loads/multiplies, and translate.
        const bool translation = op == 0x1C || ((op == 0x17 || op == 0x19) && k >= 9) ||
                                 ((op == 0x16 || op == 0x18) && k >= 12 && k < 15);
        if (std::abs(d) > (translation ? translation_limit : kJumpLinear)) return true;
    }
    return false;
}

// The camera: the first matrix load in position mode (a change of the projection is checked on its own:
// projection_jumped).
size_t camera_load(const std::vector<Entry>& e) {
    uint32_t mode = 0;
    for (size_t i = 0; i < e.size(); i += entry_count(e[i].op)) {
        if (e[i].op == 0x10) mode = e[i].param & 3;
        if ((e[i].op == 0x16 || e[i].op == 0x17) && (mode == 1 || mode == 2)) return i;
    }
    return SIZE_MAX;
}

// The projection: the first matrix load in projection mode.
size_t projection_load(const std::vector<Entry>& e) {
    uint32_t mode = 0;
    for (size_t i = 0; i < e.size(); i += entry_count(e[i].op)) {
        if (e[i].op == 0x10) mode = e[i].param & 3;
        if ((e[i].op == 0x16 || e[i].op == 0x17) && mode == 0) return i;
    }
    return SIZE_MAX;
}

// A projection whose shape changed between two scenes is a cut, not a move: its aspect (the widescreen hooks of
// Phantom Hourglass and Spirit Tracks widen the game's projection, and switching widescreen changes it), or its field of
// view by more than a quarter (a different camera). A slow zoom is blended like any matrix.
constexpr double kJumpAspect = 0.01;
constexpr double kJumpFov = 0.25;
bool projection_jumped(const std::vector<Entry>& a, const std::vector<Entry>& b) {
    const size_t pa = projection_load(a), pb = projection_load(b);
    if (pa == SIZE_MAX || pb == SIZE_MAX || a[pa].op != b[pb].op) return false;
    const size_t n = size_t(entry_count(b[pb].op));
    if (pa + n > a.size() || pb + n > b.size()) return false;
    const size_t yy = b[pb].op == 0x16 ? 5 : 4;  // [1][1] (rows of 4 in a 4x4 load, of 3 in a 4x3 one); [0][0] is first
    const double xa = int32_t(a[pa].param), ya = int32_t(a[pa + yy].param);
    const double xb = int32_t(b[pb].param), yb = int32_t(b[pb + yy].param);
    if (xa == xb && ya == yb) return false;
    if (xa == 0 || ya == 0 || xb == 0 || yb == 0) return true;
    return std::abs((xb / yb) / (xa / ya) - 1) > kJumpAspect || std::abs(yb / ya - 1) > kJumpFov;
}

// Rotations are blended along the shortest arc (element-wise blending shrinks a turning object: by 3.4% at the
// midpoint of a 30-degree turn). A turn further than this between two scenes is a snap, not a turn: near 180 degrees
// the direction is ambiguous anyway.
constexpr double kJumpAngle = 120.0 * 3.14159265358979323846 / 180.0;
// The stretch part of a matrix (scale and shear) jumped if an element moved further than this.
constexpr double kJumpStretch = 0.5;

using Mat3 = std::array<std::array<double, 3>, 3>;

double det(const Mat3& m) {
    return m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
           m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
}

Mat3 mul(const Mat3& a, const Mat3& b) {
    Mat3 r{};
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            for (int k = 0; k < 3; k++) r[i][j] += a[i][k] * b[k][j];
    return r;
}

Mat3 transpose(const Mat3& m) {
    Mat3 r{};
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) r[i][j] = m[j][i];
    return r;
}

// The rotation of a matrix: the orthogonal factor of its polar decomposition, by Newton's iteration
// Q <- (Q + Q^-T) / 2. False for a degenerate matrix (an object scaled to nothing).
bool rotation_of(const Mat3& m, Mat3& q) {
    if (std::abs(det(m)) < 1e-9) return false;
    q = m;
    for (int it = 0; it < 30; it++) {
        const double d = det(q);
        if (std::abs(d) < 1e-12) return false;
        Mat3 inv_t{};  // the inverse transposed: the cofactor matrix over the determinant
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) {
                const int i1 = (i + 1) % 3, i2 = (i + 2) % 3, j1 = (j + 1) % 3, j2 = (j + 2) % 3;
                inv_t[i][j] = (q[i1][j1] * q[i2][j2] - q[i1][j2] * q[i2][j1]) / d;
            }
        double change = 0;
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) {
                const double v = (q[i][j] + inv_t[i][j]) / 2;
                change = std::max(change, std::abs(v - q[i][j]));
                q[i][j] = v;
            }
        if (change < 1e-12) return true;
    }
    return true;
}

using Quat = std::array<double, 4>;  // w, x, y, z

Quat to_quat(const Mat3& m) {
    Quat q;
    const double tr = m[0][0] + m[1][1] + m[2][2];
    if (tr > 0) {
        const double s = std::sqrt(tr + 1) * 2;
        q = {s / 4, (m[2][1] - m[1][2]) / s, (m[0][2] - m[2][0]) / s, (m[1][0] - m[0][1]) / s};
    } else if (m[0][0] > m[1][1] && m[0][0] > m[2][2]) {
        const double s = std::sqrt(1 + m[0][0] - m[1][1] - m[2][2]) * 2;
        q = {(m[2][1] - m[1][2]) / s, s / 4, (m[0][1] + m[1][0]) / s, (m[0][2] + m[2][0]) / s};
    } else if (m[1][1] > m[2][2]) {
        const double s = std::sqrt(1 + m[1][1] - m[0][0] - m[2][2]) * 2;
        q = {(m[0][2] - m[2][0]) / s, (m[0][1] + m[1][0]) / s, s / 4, (m[1][2] + m[2][1]) / s};
    } else {
        const double s = std::sqrt(1 + m[2][2] - m[0][0] - m[1][1]) * 2;
        q = {(m[1][0] - m[0][1]) / s, (m[0][2] + m[2][0]) / s, (m[1][2] + m[2][1]) / s, s / 4};
    }
    return q;
}

Mat3 from_quat(const Quat& q) {
    const double w = q[0], x = q[1], y = q[2], z = q[3];
    return {{{1 - 2 * (y * y + z * z), 2 * (x * y - w * z), 2 * (x * z + w * y)},
             {2 * (x * y + w * z), 1 - 2 * (x * x + z * z), 2 * (y * z - w * x)},
             {2 * (x * z - w * y), 2 * (y * z + w * x), 1 - 2 * (x * x + y * y)}}};
}

// Where a matrix command keeps its 3x3 part: the parameter index of each row.
bool linear_rows(uint8_t op, int rows[3]) {
    switch (op) {
    case 0x16: case 0x18: rows[0] = 0, rows[1] = 4, rows[2] = 8; return true;           // 4x4
    case 0x17: case 0x19: case 0x1A: rows[0] = 0, rows[1] = 3, rows[2] = 6; return true;  // 4x3, 3x3
    default: return false;
    }
}

enum class Linear { Blended, Jumped, Unsupported };

// Blends the 3x3 part of the matrix command at a[ia] / out[ib] by fraction t from a: the rotation along the shortest
// arc, the rest (M = S R, with S the scale and shear) linearly. Unsupported when either matrix is degenerate or only
// one is mirrored; the caller then blends element-wise.
Linear blend_linear(const std::vector<Entry>& a, size_t ia, std::vector<Entry>& out, size_t ib, double t) {
    int rows[3];
    if (!linear_rows(out[ib].op, rows)) return Linear::Unsupported;
    Mat3 ma, mb;
    for (int r = 0; r < 3; r++)
        for (int k = 0; k < 3; k++) {
            ma[r][k] = int32_t(a[ia + rows[r] + k].param) / 4096.0;
            mb[r][k] = int32_t(out[ib + rows[r] + k].param) / 4096.0;
        }
    Mat3 qa, qb;
    if (!rotation_of(ma, qa) || !rotation_of(mb, qb)) return Linear::Unsupported;
    const bool mirrored_a = det(qa) < 0, mirrored_b = det(qb) < 0;
    if (mirrored_a != mirrored_b) return Linear::Unsupported;
    if (mirrored_a) {  // a mirror is a rotation of the negated matrix (in 3D, negating flips the determinant)
        for (auto& row : qa)
            for (double& v : row) v = -v;
        for (auto& row : qb)
            for (double& v : row) v = -v;
    }
    // M = S R with S = M R^T; the sign of a mirror stays in S.
    const Mat3 sa = mul(ma, transpose(qa)), sb = mul(mb, transpose(qb));
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            if (std::abs(sb[i][j] - sa[i][j]) > kJumpStretch) return Linear::Jumped;
    Quat pa = to_quat(qa), pb = to_quat(qb);
    double dot = pa[0] * pb[0] + pa[1] * pb[1] + pa[2] * pb[2] + pa[3] * pb[3];
    if (dot < 0) {  // the same rotation has two quaternions: take the one on the short way round
        for (double& v : pb) v = -v;
        dot = -dot;
    }
    const double angle = 2 * std::acos(std::min(1.0, dot));
    if (angle > kJumpAngle) return Linear::Jumped;
    Quat p;
    if (dot > 0.9999) {  // nearly the same rotation: a normalised lerp is exact enough
        for (int i = 0; i < 4; i++) p[i] = pa[i] + (pb[i] - pa[i]) * t;
    } else {
        const double half = std::acos(dot), s = std::sin(half);
        const double wa = std::sin((1 - t) * half) / s, wb = std::sin(t * half) / s;
        for (int i = 0; i < 4; i++) p[i] = pa[i] * wa + pb[i] * wb;
    }
    const double len = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2] + p[3] * p[3]);
    for (double& v : p) v /= len;
    Mat3 s{};
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) s[i][j] = sa[i][j] + (sb[i][j] - sa[i][j]) * t;
    const Mat3 m = mul(s, from_quat(p));
    for (int r = 0; r < 3; r++)
        for (int k = 0; k < 3; k++) {
            const double v = std::round(m[r][k] * 4096.0);
            out[ib + rows[r] + k].param = uint32_t(int32_t(std::clamp(v, -2147483648.0, 2147483647.0)));
        }
    return Linear::Blended;
}

bool invert(const Mat3& m, Mat3& out) {
    const double d = det(m);
    if (std::abs(d) < 1e-12) return false;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) {
            const int i1 = (i + 1) % 3, i2 = (i + 2) % 3, j1 = (j + 1) % 3, j2 = (j + 2) % 3;
            out[j][i] = (m[i1][j1] * m[i2][j2] - m[i1][j2] * m[i2][j1]) / d;
        }
    return true;
}

// Row vector times matrix (the DS's convention: a point p is drawn at p M + t).
std::array<double, 3> vec_mul(const std::array<double, 3>& v, const Mat3& m) {
    std::array<double, 3> r{};
    for (int j = 0; j < 3; j++) r[j] = v[0] * m[0][j] + v[1] * m[1][j] + v[2] * m[2][j];
    return r;
}

// The camera, blended as the motion it is. Element-wise blending shrinks the world while the camera turns (by 1.5%
// halfway through a 20-degree turn), and an interpolated frame shrunk between two that are not makes the picture
// pulse as the camera turns. Here the rotation goes along the shortest arc (blend_linear), and the translation is
// chosen so that the world points the two cameras see at the same place stay there: the axis the camera turned
// about. Turning in place, that is the eye; orbiting a target (the game's camera around Link), the target; sliding
// without turning, every point moves linearly, as element-wise. Found by least squares (the closest point of the axis
// to the two eyes), and any slide along it is blended linearly. False when the matrices do not decompose (the caller
// then blends element-wise).
// With `depth` (the view depth of what is at the middle of the picture: the train, Link), the camera turns about the
// point it looks at instead: a camera following the train turns about the train, which moves meanwhile, so no world
// point stands still in the view and least squares lands anywhere along the turn (the train wobbled in the middle of
// the picture while the camera turned). The point at that depth straight ahead goes in a straight line from where the
// first camera looks to where the second does, and stays straight ahead.
bool blend_camera(const std::vector<Entry>& a, size_t ia, std::vector<Entry>& out, size_t ib, double t,
                  double depth = std::nan("")) {
    const uint8_t op = out[ib].op;
    int rows[3], trans;
    if (!linear_rows(op, rows)) return false;
    if (op == 0x16) trans = 12;
    else if (op == 0x17) trans = 9;
    else return false;
    Mat3 ra, rb;
    std::array<double, 3> ta, tb;
    for (int r = 0; r < 3; r++) {
        for (int k = 0; k < 3; k++) {
            ra[r][k] = int32_t(a[ia + rows[r] + k].param) / 4096.0;
            rb[r][k] = int32_t(out[ib + rows[r] + k].param) / 4096.0;
        }
        ta[r] = int32_t(a[ia + trans + r].param) / 4096.0;
        tb[r] = int32_t(out[ib + trans + r].param) / 4096.0;
    }
    Mat3 ia_inv, ib_inv;
    if (!invert(ra, ia_inv) || !invert(rb, ib_inv)) return false;
    // The eyes: the world points drawn at the view's origin, p R + t = 0.
    const std::array<double, 3> na{-ta[0], -ta[1], -ta[2]}, nb{-tb[0], -tb[1], -tb[2]};
    const std::array<double, 3> ea = vec_mul(na, ia_inv), eb = vec_mul(nb, ib_inv);
    // W (Ra - Rb) = tb - ta, least squares, held near the eyes' midpoint along the axis (where it is free): W (D D^T
    // + eps I) = (tb - ta) D^T + eps W0.
    Mat3 d{};
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) d[i][j] = ra[i][j] - rb[i][j];
    const Mat3 ddt = mul(d, transpose(d));
    const double size = ddt[0][0] + ddt[1][1] + ddt[2][2];
    if (size < 1e-10) return false;  // (no turn: element-wise is exact)
    const double eps = size * 1e-6;
    Mat3 n = ddt;
    for (int i = 0; i < 3; i++) n[i][i] += eps;
    std::array<double, 3> rhs = vec_mul({tb[0] - ta[0], tb[1] - ta[1], tb[2] - ta[2]}, transpose(d));
    for (int i = 0; i < 3; i++) rhs[i] += eps * (ea[i] + eb[i]) / 2;
    Mat3 n_inv;
    if (!invert(n, n_inv)) return false;
    std::array<double, 3> w = vec_mul(rhs, n_inv);
    // Where the two cameras draw it, blended (they differ by the slide along the axis, and what least squares left).
    const std::array<double, 3> wa = vec_mul(w, ra), wb = vec_mul(w, rb);
    if (blend_linear(a, ia, out, ib, t) != Linear::Blended) return false;
    Mat3 rm;
    for (int r = 0; r < 3; r++)
        for (int k = 0; k < 3; k++) rm[r][k] = int32_t(out[ib + rows[r] + k].param) / 4096.0;
    std::array<double, 3> want{};  // where `w` is drawn by the blended camera
    if (!std::isnan(depth)) {
        // The points looked at (straight ahead, at `depth`): each camera draws its own at (0, 0, depth).
        const std::array<double, 3> da = vec_mul({0, 0, 1}, ia_inv), db = vec_mul({0, 0, 1}, ib_inv);
        for (int k = 0; k < 3; k++) w[k] = ea[k] + depth * da[k] + ((eb[k] + depth * db[k]) - (ea[k] + depth * da[k])) * t;
        want = {0, 0, depth};
    } else {
        for (int r = 0; r < 3; r++) want[r] = (wa[r] + ta[r]) + ((wb[r] + tb[r]) - (wa[r] + ta[r])) * t;
    }
    const std::array<double, 3> wm = vec_mul(w, rm);
    for (int r = 0; r < 3; r++) {
        const double v = want[r] - wm[r];
        out[ib + trans + r].param = uint32_t(int32_t(std::clamp(std::round(v * 4096.0), -2147483648.0, 2147483647.0)));
    }
    return true;
}

// A 4x3 affine matrix as the DS uses them: a point p is drawn at p R + t.
struct Affine {
    Mat3 r{};
    std::array<double, 3> t{};
};

// The matrix of a 4x4 or 4x3 load at e[i] (false for other commands).
bool read_affine(const std::vector<Entry>& e, size_t i, Affine& m) {
    int rows[3], trans;
    if (e[i].op == 0x16) trans = 12;
    else if (e[i].op == 0x17) trans = 9;
    else return false;
    linear_rows(e[i].op, rows);
    for (int k = 0; k < 3; k++) {
        for (int c = 0; c < 3; c++) m.r[k][c] = int32_t(e[i + rows[k] + c].param) / 4096.0;
        m.t[k] = int32_t(e[i + trans + k].param) / 4096.0;
    }
    return true;
}

void write_affine(std::vector<Entry>& e, size_t i, const Affine& m) {
    int rows[3];
    const int trans = e[i].op == 0x16 ? 12 : 9;
    linear_rows(e[i].op, rows);
    const auto fx = [](double v) { return uint32_t(int32_t(std::clamp(std::round(v * 4096.0), -2147483648.0, 2147483647.0))); };
    for (int k = 0; k < 3; k++) {
        for (int c = 0; c < 3; c++) e[i + rows[k] + c].param = fx(m.r[k][c]);
        e[i + trans + k].param = fx(m.t[k]);
    }
}

// x then y: p (x y) = (p x) y.
Affine then(const Affine& x, const Affine& y) {
    Affine m;
    m.r = mul(x.r, y.r);
    m.t = vec_mul(x.t, y.r);
    for (int k = 0; k < 3; k++) m.t[k] += y.t[k];
    return m;
}

bool inverse(const Affine& x, Affine& m) {
    if (!invert(x.r, m.r)) return false;
    m.t = vec_mul(x.t, m.r);
    for (double& v : m.t) v = -v;
    return true;
}

enum class World { Blended, Jumped, Unsupported };

// A matrix the game loads whole (not the camera, and not multiplied onto it): a billboard, or any object whose matrix
// the game made with the camera in it. Blended as itself, its turn and slide would be the view's (a straight line
// across the picture) while the world around it turns with the camera (blend_camera): trees and rocks slid against
// the ground while the train turned. Here it is taken back into the world with each scene's camera (M C^-1), blended
// there (the rotation along the shortest arc, the translation in a straight line in the world), and put in front of
// the blended camera.
World blend_in_world(const std::vector<Entry>& a, size_t ia, const std::vector<Entry>& b, size_t ib,
                     std::vector<Entry>& out, const Affine& cam_a, const Affine& cam_b, const Affine& cam_out, double t) {
    Affine ma, mb, ca_inv, cb_inv;
    if (!read_affine(a, ia, ma) || !read_affine(b, ib, mb) || !inverse(cam_a, ca_inv) || !inverse(cam_b, cb_inv))
        return World::Unsupported;
    const Affine oa = then(ma, ca_inv), ob = then(mb, cb_inv);  // the object in the world
    for (int k = 0; k < 3; k++)
        if (std::abs(ob.t[k] - oa.t[k]) > kJumpObject / 4096.0) return World::Jumped;  // (it jumped)
    Mat3 qa, qb;
    if (!rotation_of(oa.r, qa) || !rotation_of(ob.r, qb)) return World::Unsupported;
    if ((det(qa) < 0) != (det(qb) < 0)) return World::Unsupported;
    if (det(qa) < 0) {
        for (auto& row : qa)
            for (double& v : row) v = -v;
        for (auto& row : qb)
            for (double& v : row) v = -v;
    }
    const Mat3 sa = mul(oa.r, transpose(qa)), sb = mul(ob.r, transpose(qb));
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            if (std::abs(sb[i][j] - sa[i][j]) > kJumpStretch) return World::Jumped;
    Quat pa = to_quat(qa), pb = to_quat(qb);
    double dot = pa[0] * pb[0] + pa[1] * pb[1] + pa[2] * pb[2] + pa[3] * pb[3];
    if (dot < 0) {
        for (double& v : pb) v = -v;
        dot = -dot;
    }
    if (2 * std::acos(std::min(1.0, dot)) > kJumpAngle) return World::Jumped;
    Quat q;
    if (dot > 0.9999) {
        for (int i = 0; i < 4; i++) q[i] = pa[i] + (pb[i] - pa[i]) * t;
    } else {
        const double half = std::acos(dot), sn = std::sin(half);
        const double wa = std::sin((1 - t) * half) / sn, wb = std::sin(t * half) / sn;
        for (int i = 0; i < 4; i++) q[i] = pa[i] * wa + pb[i] * wb;
    }
    const double len = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    for (double& v : q) v /= len;
    Mat3 st{};
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) st[i][j] = sa[i][j] + (sb[i][j] - sa[i][j]) * t;
    Affine o;
    o.r = mul(st, from_quat(q));
    for (int k = 0; k < 3; k++) o.t[k] = oa.t[k] + (ob.t[k] - oa.t[k]) * t;
    write_affine(out, ib, then(o, cam_out));
    return World::Blended;
}

}  // namespace

namespace {
double middle_depth(const std::vector<Entry>& e);
}  // namespace

std::vector<size_t> entry_map(const std::vector<Entry>& a, const std::vector<Entry>& b) {
    std::vector<size_t> to_a(b.size(), SIZE_MAX);
    const std::vector<Chunk> ca = chunks(a), cb = chunks(b);
    for (const auto& [i, j] : chunk_pairs(a, b, ca, cb))
        for (size_t k = 0; k < cb[j].entries; k++) to_a[cb[j].first + k] = ca[i].first + k;
    return to_a;
}

namespace {

// The parameters of a matrix command that hold its translation.
bool translation_params(uint8_t op, int& first, int& count) {
    switch (op) {
    case 0x1C: first = 0, count = 3; return true;
    case 0x17: case 0x19: first = 9, count = 3; return true;
    case 0x16: case 0x18: first = 12, count = 3; return true;
    default: return false;
    }
}

// A slot that moves further than this in one scene, at a speed this much off the one it had, was taken by another
// object (blend's `older`).
constexpr int64_t kReuseMove = 0x1000;  // 1 unit

}  // namespace

Blend blend(const std::vector<Entry>& a, const std::vector<Entry>& b, std::vector<Entry>& out, int num, int den,
            std::vector<char>* why, const std::vector<Entry>* older, const std::vector<size_t>* a_to_older) {
    if (why) why->assign(b.size(), 0);
    const auto mark = [&](size_t i, char c) {
        if (why && i < why->size()) (*why)[i] = c;
    };
    // A camera cut: show the new scene as it is.
    const size_t cam_a = camera_load(a), cam_b = camera_load(b);
    if (cam_a != SIZE_MAX && cam_b != SIZE_MAX && b[cam_b].op == a[cam_a].op &&
        cam_b + entry_count(b[cam_b].op) <= b.size() &&
        cam_a + entry_count(a[cam_a].op) <= a.size() && jumped(a, cam_a, b, cam_b)) {
        return {0, 0, true};
    }
    if (projection_jumped(a, b)) return {0, 0, true};
    const auto lerp = [&](uint32_t x, uint32_t y) {
        const int64_t from = int32_t(y), to = int32_t(x);  // from the new scene back towards the old one
        return uint32_t(int32_t(from + (to - from) * (den - num) / den));
    };
    // The matrix mode each command of `b` runs in: object matrices are the ones in the position modes.
    std::vector<uint8_t> mode(b.size(), 0);
    for (size_t i = 0, m = 0; i < b.size(); i += entry_count(b[i].op)) {
        if (b[i].op == 0x10) m = b[i].param & 3;
        mode[i] = uint8_t(m);
    }
    size_t blended = 0, snapped = 0;
    // Blends the matrix commands of a run of commands that is the same in both scenes.
    // The game loads its camera again and again in one scene (Spirit Tracks: some fifteen times, before groups of
    // objects). Every copy is blended as the camera is, so that what is drawn after each stays with the rest of the
    // world while the camera turns (blended as an object, a copy's turn was another, and its objects slid against the
    // world).
    const auto is_camera = [&](size_t ja, size_t jb) {
        if (cam_a == SIZE_MAX || cam_b == SIZE_MAX || b[jb].op != b[cam_b].op || a[ja].op != a[cam_a].op) return false;
        const size_t len = size_t(entry_count(b[jb].op));
        if (jb + len > b.size() || ja + len > a.size() || cam_a + len > a.size() || cam_b + len > b.size()) return false;
        for (size_t p = 0; p < len; p++)
            if (b[jb + p].param != b[cam_b + p].param || a[ja + p].param != a[cam_a + p].param) return false;
        return true;
    };
    Affine cam_a_m, cam_b_m;
    const bool have_cameras = cam_a != SIZE_MAX && cam_b != SIZE_MAX && a[cam_a].op == b[cam_b].op &&
                              cam_a + entry_count(a[cam_a].op) <= a.size() && cam_b + entry_count(b[cam_b].op) <= b.size() &&
                              read_affine(a, cam_a, cam_a_m) && read_affine(b, cam_b, cam_b_m);
    // The camera is blended first, on its own: whatever is drawn after it (or after a copy of it) needs it blended,
    // even where the streams do not line up around it. (When an object comes or goes, the run of commands around the
    // camera, or one of its copies, can differ in length between the scenes and is not aligned: left as in `b`, it put
    // everything drawn after it one scene ahead of the rest, which jumped while the camera turned.)
    const size_t cam_len = have_cameras ? size_t(entry_count(b[cam_b].op)) : 0;
    bool cam_changed = false;
    for (size_t p = 0; p < cam_len; p++) cam_changed |= a[cam_a + p].param != b[cam_b + p].param;
    char cam_how = 0;
    if (cam_changed) {
        if (blend_camera(a, cam_a, out, cam_b, double(num) / den, middle_depth(b))) {
            cam_how = 'C';
        } else {
            // No turn, or no decomposition: element-wise (exact for a slide).
            for (size_t p = 0; p < cam_len; p++) out[cam_b + p].param = lerp(a[cam_a + p].param, b[cam_b + p].param);
            cam_how = 'X';
        }
        for (size_t p = 0; p < cam_len; p++) blended += a[cam_a + p].param != b[cam_b + p].param;
        mark(cam_b, cam_how);
    }
    // Whether the matrix command at b[jb] is a copy of the camera (the same command and parameters).
    const auto camera_copy = [&](size_t jb) {
        if (!cam_how || jb == cam_b || b[jb].op != b[cam_b].op || jb + cam_len > b.size()) return false;
        for (size_t p = 0; p < cam_len; p++)
            if (b[jb + p].param != b[cam_b + p].param) return false;
        return true;
    };
    std::vector<bool> done(cam_how ? b.size() : 0, false);
    const auto copy_camera = [&](size_t jb) {
        for (size_t p = 0; p < cam_len; p++) out[jb + p].param = out[cam_b + p].param;
        done[jb] = true;
        mark(jb, cam_how == 'C' ? 'c' : 'x');
    };
    // Whether the object matrix at a[ja] / b[jb] moved more than a unit with a speed that is not the one it had from
    // `older` to `a` (by more than a unit a scene): a moving object keeps its speed, a slot given to another object
    // does not (standing still, then a jump; or a forest's slots, each a different tree every scene).
    const auto reused = [&](size_t ja, size_t jb) {
        int first, count;
        if (!older || !a_to_older || ja >= a_to_older->size() || !translation_params(b[jb].op, first, count)) return false;
        const size_t jo = (*a_to_older)[ja];
        if (jo == SIZE_MAX || jo + size_t(first + count) > older->size() || (*older)[jo].op != a[ja].op) return false;
        int64_t now = 0, change = 0;
        for (int k = first; k < first + count; k++) {
            const int64_t v0 = int64_t(int32_t(a[ja + k].param)) - int32_t((*older)[jo + k].param);
            const int64_t v1 = int64_t(int32_t(b[jb + k].param)) - int32_t(a[ja + k].param);
            now = std::max<int64_t>(now, std::abs(v1));
            change = std::max<int64_t>(change, std::abs(v1 - v0));
        }
        return now > kReuseMove && change > kReuseMove;
    };
    const auto blend_range = [&](size_t ia, size_t ib, size_t n) {
        for (size_t k = 0; k < n;) {
            const uint8_t op = out[ib + k].op;
            const size_t len = std::min<size_t>(entry_count(op), n - k);
            const size_t ja = ia + k, jb = ib + k;
            k += len;
            if (!is_matrix_param_op(op) || len != size_t(entry_count(op))) continue;
            bool changed = false;
            for (size_t p = 0; p < len; p++) changed |= a[ja + p].param != b[jb + p].param;
            if (!changed) {
                mark(jb, '=');
                continue;
            }
            // Object matrices turn along the shortest arc; the camera too, about the axis it turned about
            // (blend_camera). (Its element-wise jumps are what detects cuts, above.)
            int rows[3];
            Linear linear = Linear::Unsupported;
            const bool camera = jb == cam_b || is_camera(ja, jb);
            if (camera && cam_how) {  // (blended above)
                if (jb != cam_b) {
                    copy_camera(jb);
                    for (size_t p = 0; p < len; p++) blended += a[ja + p].param != b[jb + p].param;
                }
                continue;
            }
            if (camera) mark(jb, 'X');
            // A whole matrix loaded after the camera: blended in the world, before the blended camera.
            if ((op == 0x16 || op == 0x17) && (mode[jb] == 1 || mode[jb] == 2) && have_cameras && jb > cam_b) {
                Affine cam_out;
                read_affine(out, cam_b, cam_out);
                const World w = blend_in_world(a, ja, b, jb, out, cam_a_m, cam_b_m, cam_out, double(num) / den);
                if (w == World::Blended) {
                    for (size_t p = 0; p < len; p++) blended += out[jb + p].param != b[jb + p].param;
                    mark(jb, 'W');
                    continue;
                }
                if (w == World::Jumped) {
                    ++snapped;
                    mark(jb, 'w');
                    continue;
                }
            }
            if ((mode[jb] == 1 || mode[jb] == 2) && jb != cam_b && !is_camera(ja, jb) && linear_rows(op, rows)) {
                if (jumped(a, ja, out, jb, /*outside_3x3=*/true, kJumpObject) || reused(ja, jb)) {
                    ++snapped;
                    mark(jb, 'S');
                    continue;
                }
                linear = blend_linear(a, ja, out, jb, double(num) / den);
                if (linear == Linear::Jumped) {
                    ++snapped;
                    mark(jb, 'S');
                    continue;
                }
            }
            const bool object = (mode[jb] == 1 || mode[jb] == 2) && !camera;
            if (linear == Linear::Unsupported && jumped(a, ja, out, jb, false, object ? kJumpObject : kJumpTranslation)) {
                ++snapped;
                mark(jb, 'S');
                continue;
            }
            if (object && reused(ja, jb)) {
                ++snapped;
                mark(jb, 'S');
                continue;
            }
            if (!camera) mark(jb, linear == Linear::Blended ? 'L' : 'E');
            for (size_t p = 0; p < len; p++) {
                if (a[ja + p].param == b[jb + p].param) continue;
                ++blended;
                const auto in_row = [&](int r) { return p >= size_t(rows[r]) && p < size_t(rows[r]) + 3; };
                const bool in_3x3 = linear == Linear::Blended && (in_row(0) || in_row(1) || in_row(2));
                if (!in_3x3) out[jb + p].param = lerp(a[ja + p].param, b[jb + p].param);
            }
        }
    };
    const std::vector<Chunk> ca = chunks(a), cb = chunks(b);
    for (const auto& [i, j] : chunk_pairs(a, b, ca, cb)) blend_range(ca[i].first, cb[j].first, cb[j].entries);
    // The copies of the camera where the streams did not line up.
    if (cam_how)
        for (size_t i = 0; i < b.size(); i += entry_count(b[i].op))
            if (!done[i] && (mode[i] == 1 || mode[i] == 2) && camera_copy(i)) {
                copy_camera(i);
                blended += cam_len;
            }
    return {blended, snapped, false};
}

// ---------------------------------------------------------------------------------------------------------------
// Debugging: where the draws of a blended scene end up on screen (trace_blend)

namespace {

using Mat4 = std::array<std::array<double, 4>, 4>;

Mat4 identity4() {
    Mat4 m{};
    for (int i = 0; i < 4; i++) m[size_t(i)][size_t(i)] = 1;
    return m;
}

Mat4 mul4(const Mat4& a, const Mat4& b) {
    Mat4 r{};
    for (size_t i = 0; i < 4; i++)
        for (size_t j = 0; j < 4; j++)
            for (size_t k = 0; k < 4; k++) r[i][j] += a[i][k] * b[k][j];
    return r;
}

// A draw: the first vertex after a BEGIN_VTXS, on screen.
struct Draw {
    size_t index = 0;            // its BEGIN_VTXS
    double x = 0, y = 0, w = 0;  // screen pixels, and the clip w (behind the eye when <= 0)
    uint32_t tex = 0, attr = 0;
    std::vector<size_t> chain;     // the matrix commands that made the position matrix, in order
    std::array<double, 3> view{};  // the vertex in view space (position matrix only)
    Mat4 pos{};                    // the position matrix
};

// Runs a stream's matrix stacks (projection and position; the vector and texture matrices do not move vertices).
std::vector<Draw> draws(const std::vector<Entry>& e) {
    std::vector<Draw> out;
    Mat4 proj = identity4(), pos = identity4(), proj_saved = identity4();
    std::array<Mat4, 32> stack;
    std::array<std::vector<size_t>, 32> stack_chain;
    std::vector<size_t> chain;
    int sp = 0, mode = 0;
    uint32_t tex = 0, attr = 0, pending_attr = 0;
    std::array<int32_t, 3> v{};
    bool want = false;
    size_t begin = 0;
    const auto param = [&](size_t i) { return int32_t(e[i].param) / 4096.0; };
    for (size_t i = 0; i < e.size();) {
        const uint8_t op = e[i].op;
        const size_t n = size_t(entry_count(op));
        if (i + n > e.size()) break;
        Mat4 m = identity4();
        bool load = false, mult = false;
        switch (op) {
        case 0x10: mode = int(e[i].param & 3); break;
        case 0x11:
            if (mode == 0) proj_saved = proj;
            else if (mode != 3) {
                stack[size_t(sp & 31)] = pos, stack_chain[size_t(sp & 31)] = chain;
                sp = std::min(sp + 1, 31);
            }
            break;
        case 0x12:
            if (mode == 0) proj = proj_saved;
            else if (mode != 3) {
                int k = int(e[i].param & 63);
                if (k >= 32) k -= 64;
                sp = std::clamp(sp - k, 0, 31);
                pos = stack[size_t(sp)], chain = stack_chain[size_t(sp)];
            }
            break;
        case 0x13:
            if (mode == 0) proj_saved = proj;
            else if (mode != 3) stack[e[i].param & 31] = pos, stack_chain[e[i].param & 31] = chain;
            break;
        case 0x14:
            if (mode == 0) proj = proj_saved;
            else if (mode != 3) pos = stack[e[i].param & 31], chain = stack_chain[e[i].param & 31];
            break;
        case 0x15: load = true; break;
        case 0x16: case 0x18:
            for (size_t k = 0; k < 16; k++) m[k / 4][k % 4] = param(i + k);
            (op == 0x16 ? load : mult) = true;
            break;
        case 0x17: case 0x19:
            for (size_t k = 0; k < 12; k++) m[k / 3][k % 3] = param(i + k);
            (op == 0x17 ? load : mult) = true;
            break;
        case 0x1A:
            for (size_t k = 0; k < 9; k++) m[k / 3][k % 3] = param(i + k);
            mult = true;
            break;
        case 0x1B:
            for (size_t k = 0; k < 3; k++) m[k][k] = param(i + k);
            mult = true;
            break;
        case 0x1C:
            for (size_t k = 0; k < 3; k++) m[3][k] = param(i + k);
            mult = true;
            break;
        case 0x29: pending_attr = e[i].param; break;
        case 0x2A: tex = e[i].param; break;
        case 0x40:
            want = true, begin = i, attr = pending_attr;
            break;
        case 0x23:
            v[0] = int16_t(e[i].param & 0xFFFF), v[1] = int16_t(e[i].param >> 16), v[2] = int16_t(e[i + 1].param & 0xFFFF);
            break;
        case 0x24:
            for (size_t k = 0; k < 3; k++) {
                int x = int((e[i].param >> (10 * k)) & 0x3FF);
                if (x >= 512) x -= 1024;
                v[k] = x * 64;
            }
            break;
        case 0x25: v[0] = int16_t(e[i].param & 0xFFFF), v[1] = int16_t(e[i].param >> 16); break;
        case 0x26: v[0] = int16_t(e[i].param & 0xFFFF), v[2] = int16_t(e[i].param >> 16); break;
        case 0x27: v[1] = int16_t(e[i].param & 0xFFFF), v[2] = int16_t(e[i].param >> 16); break;
        case 0x28:
            for (size_t k = 0; k < 3; k++) {
                int x = int((e[i].param >> (10 * k)) & 0x3FF);
                if (x >= 512) x -= 1024;
                v[k] += x / 8;
            }
            break;
        default: break;
        }
        if (load || mult) {
            if (mode == 0) proj = load ? m : mul4(m, proj);
            else if (mode != 3) {
                pos = load ? m : mul4(m, pos);
                if (load) chain.clear();
                if (chain.size() < 12) chain.push_back(i);
            }
        }
        if (want && op >= 0x23 && op <= 0x28) {
            want = false;
            const std::array<double, 4> p{v[0] / 4096.0, v[1] / 4096.0, v[2] / 4096.0, 1};
            std::array<double, 4> vw{}, c{};
            for (size_t j = 0; j < 4; j++)
                for (size_t k = 0; k < 4; k++) vw[j] += p[k] * pos[k][j];
            for (size_t j = 0; j < 4; j++)
                for (size_t k = 0; k < 4; k++) c[j] += vw[k] * proj[k][j];
            Draw d;
            d.index = begin, d.tex = tex, d.attr = attr, d.chain = chain, d.w = c[3];
            d.view = {vw[0], vw[1], vw[2]};
            d.pos = pos;
            if (std::abs(c[3]) > 1e-9) d.x = (c[0] / c[3] + 1) * 128, d.y = (1 - c[1] / c[3]) * 96;
            out.push_back(d);
        }
        i += n;
    }
    return out;
}

}  // namespace

std::string trace_blend(const std::vector<Entry>& a, const std::vector<Entry>& b, const std::vector<Entry>& out,
                        double t, const std::vector<char>& why, double threshold, const std::vector<double>* prev_out,
                        std::vector<double>* this_out) {
    const std::vector<size_t> to_a = entry_map(a, b);
    const std::vector<Draw> da = draws(a), db = draws(b), dout = draws(out);
    std::vector<const Draw*> a_at(a.size(), nullptr);
    for (const Draw& d : da) a_at[d.index] = &d;
    std::string text;
    char line[512];
    int total = 0, matched = 0, off = 0;
    double worst = 0;
    if (this_out) this_out->assign(2 * b.size(), std::nan(""));
    struct Jerk {
        double jerk, step;
        const Draw* d;
        double p[4][2];
    };
    std::vector<Jerk> jerks;
    const auto on_screen = [](const Draw& d) { return d.w > 0 && d.x > -60 && d.x < 316 && d.y > -20 && d.y < 212; };
    for (size_t k = 0; k < db.size() && k < dout.size(); k++) {
        const Draw& nb = db[k];
        const Draw& no = dout[k];
        ++total;
        if (this_out && nb.index == no.index && no.w > 0) (*this_out)[2 * no.index] = no.x, (*this_out)[2 * no.index + 1] = no.y;
        if (nb.index != no.index || to_a[nb.index] == SIZE_MAX || !a_at[to_a[nb.index]]) continue;
        const Draw& na = *a_at[to_a[nb.index]];
        ++matched;
        if (na.w <= 0 || nb.w <= 0 || no.w <= 0) continue;
        const size_t ia = to_a[nb.index];
        if (prev_out && 2 * ia + 1 < prev_out->size() && !std::isnan((*prev_out)[2 * ia]) && on_screen(na) && on_screen(nb) &&
            on_screen(no)) {
            Jerk j{};
            const double p[4][2] = {{(*prev_out)[2 * ia], (*prev_out)[2 * ia + 1]}, {na.x, na.y}, {no.x, no.y}, {nb.x, nb.y}};
            std::memcpy(j.p, p, sizeof p);
            for (int s = 0; s < 2; s++)
                for (int c = 0; c < 2; c++) {
                    const double d1 = p[s + 1][c] - p[s][c], d2 = p[s + 2][c] - p[s + 1][c];
                    j.jerk = std::max(j.jerk, std::abs(d2 - d1));
                    j.step = std::max(j.step, std::abs(d2));
                }
            j.d = &nb;
            jerks.push_back(j);
        }
        const double ex = na.x + (nb.x - na.x) * t, ey = na.y + (nb.y - na.y) * t;
        const double err = std::max(std::abs(no.x - ex), std::abs(no.y - ey));
        const double moved = std::max(std::abs(nb.x - na.x), std::abs(nb.y - na.y));
        if (err <= threshold) continue;
        ++off;
        worst = std::max(worst, err);
        std::snprintf(line, sizeof line,
                      "  draw @%zu tex %08x attr %08x: a (%.1f,%.1f) b (%.1f,%.1f) out (%.1f,%.1f) expected (%.1f,%.1f) "
                      "err %.1f moved %.1f | view z a %.2f b %.2f out %.2f | chain",
                      nb.index, nb.tex, nb.attr, na.x, na.y, nb.x, nb.y, no.x, no.y, ex, ey, err, moved, na.view[2],
                      nb.view[2], no.view[2]);
        text += line;
        for (size_t c : nb.chain) {
            const char w = c < why.size() && why[c] ? why[c] : '-';
            std::snprintf(line, sizeof line, " %02x@%zu[%c]", b[c].op, c, w);
            text += line;
        }
        text += '\n';
    }
    // Animated draws (a skeleton: 4x3 multiplies on the object) change speed as their animation does; the rest is the
    // world and whole objects, whose steps should be even unless the camera or the object accelerates.
    const auto animated = [&](const Draw& d) {
        for (size_t c : d.chain)
            if (b[c].op == 0x19) return true;
        return false;
    };
    for (int kind = 0; kind < 2; kind++) {
        std::vector<double> v;
        int over[4] = {};
        for (const Jerk& j : jerks) {
            if (animated(*j.d) != (kind == 1)) continue;
            v.push_back(j.jerk);
            over[0] += j.jerk > 0.1, over[1] += j.jerk > 0.5, over[2] += j.jerk > 1, over[3] += j.jerk > 2;
        }
        if (v.empty()) continue;
        std::sort(v.begin(), v.end());
        std::snprintf(line, sizeof line,
                      "  smooth %s: %zu draws, change in step median %.2f px, p90 %.2f, p99 %.2f, max %.2f; over 0.1 px %d, "
                      "0.5 px %d, 1 px %d, 2 px %d\n",
                      kind ? "animated" : "world", v.size(), v[v.size() / 2], v[v.size() * 9 / 10], v[v.size() * 99 / 100],
                      v.back(), over[0], over[1], over[2], over[3]);
        text += line;
    }
    if (!jerks.empty()) {
        std::sort(jerks.begin(), jerks.end(), [](const Jerk& x, const Jerk& y) { return x.jerk > y.jerk; });
        for (size_t k = 0; k < jerks.size() && k < 5 && jerks[k].jerk > 1; k++) {
            const Jerk& j = jerks[k];
            std::snprintf(line, sizeof line,
                          "  jerky @%zu tex %08x attr %08x: change %.2f step %.2f: (%.2f,%.2f) (%.2f,%.2f) [%.2f,%.2f] "
                          "(%.2f,%.2f) | chain",
                          j.d->index, j.d->tex, j.d->attr, j.jerk, j.step, j.p[0][0], j.p[0][1], j.p[1][0], j.p[1][1],
                          j.p[2][0], j.p[2][1], j.p[3][0], j.p[3][1]);
            text += line;
            for (size_t c : j.d->chain) {
                const char w = c < why.size() && why[c] ? why[c] : '-';
                std::snprintf(line, sizeof line, " %02x@%zu[%c]", b[c].op, c, w);
                text += line;
            }
            text += '\n';
        }
    }
    int counts[128] = {};
    for (char c : why)
        if (c > 0) ++counts[int(c)];
    std::snprintf(line, sizeof line,
                  "  summary: %d draws, %d matched, %d off by more than %.0f px (worst %.1f); matrices C%d c%d W%d w%d L%d "
                  "E%d S%d =%d X%d\n",
                  total, matched, off, threshold, worst, counts['C'], counts['c'], counts['W'], counts['w'], counts['L'],
                  counts['E'], counts['S'], counts['='], counts['X']);
    return line + text;
}


namespace {

// The view depth of what is drawn at the middle of the picture (the median of the draws within a sixth of the
// screen of its centre), or NaN when too little is there.
double middle_depth(const std::vector<Entry>& e) {
    std::vector<double> z;
    for (const Draw& d : draws(e))
        if (d.w > 0 && std::abs(d.x - 128) < 43 && std::abs(d.y - 96) < 32) z.push_back(d.view[2]);
    if (z.empty()) return std::nan("");
    std::nth_element(z.begin(), z.begin() + long(z.size() / 2), z.end());
    return z[z.size() / 2];
}

}  // namespace

double middle_depth_of(const std::vector<Entry>& e) { return middle_depth(e); }

void apply_view(std::vector<Entry>& e, const double rot[3][3], const double move[3]) {
    const auto fx = [](double v) { return uint32_t(int32_t(std::clamp(std::round(v * 4096.0), -2147483648.0, 2147483647.0))); };
    uint32_t mode = 0;
    for (size_t i = 0; i < e.size(); i += entry_count(e[i].op)) {
        const uint8_t op = e[i].op;
        if (op == 0x10) mode = e[i].param & 3;
        if ((op != 0x16 && op != 0x17) || (mode != 1 && mode != 2) || i + size_t(entry_count(op)) > e.size()) continue;
        const int cols = op == 0x16 ? 4 : 3;
        double m[4][4] = {};
        for (int r = 0; r < 4; r++)
            for (int c = 0; c < cols; c++) m[r][c] = int32_t(e[i + size_t(r * cols + c)].param) / 4096.0;
        if (cols == 3) m[3][3] = 1;
        for (int r = 0; r < 4; r++) {
            double out[3];
            for (int c = 0; c < 3; c++) {
                out[c] = m[r][3] * move[c];
                for (int k = 0; k < 3; k++) out[c] += m[r][k] * rot[k][c];
            }
            for (int c = 0; c < 3; c++) e[i + size_t(r * cols + c)].param = fx(out[c]);
        }
    }
}

// ---------------------------------------------------------------------------------------------------------------
// Which chunks are the same object (chunk_pairs)

std::vector<std::pair<size_t, size_t>> chunk_pairs(const std::vector<Entry>& a, const std::vector<Entry>& b,
                                                   const std::vector<Chunk>& ca, const std::vector<Chunk>& cb,
                                                   size_t* found, size_t* placed) {
    std::vector<std::pair<size_t, size_t>> order;
    if (same_opcodes(a, b) && ca.size() == cb.size()) {
        for (size_t i = 0; i < cb.size(); i++) order.push_back({i, i});
    } else {
        order = matched_chunks(ca, cb);
    }
    struct Id {
        uint64_t model = 0;
        bool placed = false;
        std::array<double, 3> at{};
    };
    const auto ids = [](const std::vector<Entry>& e, const std::vector<Chunk>& c) {
        std::vector<Id> out(c.size());
        for (size_t k = 0; k < c.size(); k++) {
            uint64_t h = 1469598103934665603ull;
            for (size_t i = c[k].first; i < c[k].first + c[k].entries && i < e.size(); i++)
                if (is_vertex_op(e[i].op)) {
                    h ^= e[i].op, h *= 1099511628211ull;
                    h ^= e[i].param, h *= 1099511628211ull;
                }
            out[k].model = h;
        }
        const size_t cam = camera_load(e);
        Affine cm, ci;
        if (cam == SIZE_MAX || cam + size_t(entry_count(e[cam].op)) > e.size() || !read_affine(e, cam, cm) || !inverse(cm, ci))
            return out;
        for (const Draw& d : draws(e)) {
            const auto it = std::upper_bound(c.begin(), c.end(), d.index, [](size_t i, const Chunk& x) { return i < x.first; });
            if (it == c.begin()) continue;
            Id& id = out[size_t(it - c.begin()) - 1];
            if (id.placed) continue;
            std::array<double, 3> w = vec_mul({d.pos[3][0], d.pos[3][1], d.pos[3][2]}, ci.r);
            for (int k = 0; k < 3; k++) w[size_t(k)] += ci.t[size_t(k)];
            id.at = w, id.placed = true;
        }
        return out;
    };
    const std::vector<Id> ia = ids(a, ca), ib = ids(b, cb);
    // A chunk's size without the flush that ends the last one.
    const auto size_of = [](const std::vector<Entry>& e, const Chunk& c) {
        return c.entries && c.first + c.entries <= e.size() && e[c.first + c.entries - 1].op == 0x50 ? c.entries - 1 : c.entries;
    };
    constexpr double kSame = 0.5;  // units
    struct Candidate {
        double d;
        size_t i, j;
    };
    std::vector<Candidate> cands;
    std::unordered_multimap<uint64_t, size_t> by_model;
    for (size_t i = 0; i < ca.size(); i++)
        if (ia[i].placed) by_model.insert({ia[i].model ^ ca[i].shape, i});
    for (size_t j = 0; j < cb.size(); j++) {
        if (!ib[j].placed) continue;
        const auto [lo, hi] = by_model.equal_range(ib[j].model ^ cb[j].shape);
        for (auto it = lo; it != hi; ++it) {
            const size_t i = it->second;
            if (ca[i].shape != cb[j].shape || size_of(a, ca[i]) != size_of(b, cb[j]) || ia[i].model != ib[j].model) continue;
            double d = 0;
            for (int k = 0; k < 3; k++) d = std::max(d, std::abs(ia[i].at[size_t(k)] - ib[j].at[size_t(k)]));
            if (d < kSame) cands.push_back({d, i, j});
        }
    }
    std::sort(cands.begin(), cands.end(), [](const Candidate& x, const Candidate& y) {
        return x.d != y.d ? x.d < y.d : x.j < y.j;
    });
    std::vector<size_t> pair_of(cb.size(), SIZE_MAX);
    std::vector<bool> used(ca.size(), false);
    size_t by_place = 0;
    for (const Candidate& c : cands)
        if (!used[c.i] && pair_of[c.j] == SIZE_MAX) pair_of[c.j] = c.i, used[c.i] = true, ++by_place;
    if (found) *found = by_place;
    if (placed) {
        *placed = 0;
        for (const Id& id : ib) *placed += id.placed;
    }
    for (const auto& [i, j] : order)
        if (pair_of[j] == SIZE_MAX && !used[i] && ca[i].entries == cb[j].entries) pair_of[j] = i, used[i] = true;
    std::vector<std::pair<size_t, size_t>> out;
    for (size_t j = 0; j < cb.size(); j++)
        if (pair_of[j] != SIZE_MAX) out.push_back({pair_of[j], j});
    return out;
}

// ---------------------------------------------------------------------------------------------------------------
// Cameras (transitions between shots)

namespace {

Mat3 to_mat3(const double m[3][3]) {
    Mat3 r;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) r[size_t(i)][size_t(j)] = m[i][j];
    return r;
}

}  // namespace

bool scene_camera(const std::vector<Entry>& e, Camera& c) {
    const size_t i = camera_load(e);
    Affine m;
    if (i == SIZE_MAX || i + size_t(entry_count(e[i].op)) > e.size() || !read_affine(e, i, m)) return false;
    for (int r = 0; r < 3; r++) {
        for (int k = 0; k < 3; k++) c.r[r][k] = m.r[size_t(r)][size_t(k)];
        c.t[r] = m.t[size_t(r)];
    }
    return true;
}

bool camera_cut(const std::vector<Entry>& a, const std::vector<Entry>& b) {
    const size_t cam_a = camera_load(a), cam_b = camera_load(b);
    return cam_a != SIZE_MAX && cam_b != SIZE_MAX && b[cam_b].op == a[cam_a].op &&
           cam_b + entry_count(b[cam_b].op) <= b.size() && cam_a + entry_count(a[cam_a].op) <= a.size() &&
           jumped(a, cam_a, b, cam_b);
}

double same_place(const std::vector<Entry>& a, const std::vector<Entry>& b) {
    const std::vector<Chunk> ca = chunks(a), cb = chunks(b);
    size_t found = 0, placed = 0;
    chunk_pairs(a, b, ca, cb, &found, &placed);
    return placed ? double(found) / double(placed) : 0.0;
}

Camera camera_between(const Camera& a, double depth_a, const Camera& b, double depth_b, double s) {
    const Mat3 ra = to_mat3(a.r), rb = to_mat3(b.r);
    Mat3 ia, ib, qa, qb;
    if (!invert(ra, ia) || !invert(rb, ib) || !rotation_of(ra, qa) || !rotation_of(rb, qb) || det(qa) < 0 || det(qb) < 0)
        return s < 0.5 ? a : b;
    // The points looked at: the eye, plus depth along the view's z axis, back in the world.
    const std::array<double, 3> ea = vec_mul({-a.t[0], -a.t[1], -a.t[2]}, ia), eb = vec_mul({-b.t[0], -b.t[1], -b.t[2]}, ib);
    const std::array<double, 3> fa = vec_mul({0, 0, 1}, ia), fb = vec_mul({0, 0, 1}, ib);
    std::array<double, 3> p;
    for (size_t k = 0; k < 3; k++) {
        const double pa = ea[k] + depth_a * fa[k], pb = eb[k] + depth_b * fb[k];
        p[k] = pa + (pb - pa) * s;
    }
    const double depth = depth_a + (depth_b - depth_a) * s;
    // The rotation along the shortest arc, the rest (scale) linearly.
    Quat pa = to_quat(qa), pb = to_quat(qb);
    double dot = pa[0] * pb[0] + pa[1] * pb[1] + pa[2] * pb[2] + pa[3] * pb[3];
    if (dot < 0) {
        for (double& v : pb) v = -v;
        dot = -dot;
    }
    Quat q;
    if (dot > 0.9999) {
        for (size_t i = 0; i < 4; i++) q[i] = pa[i] + (pb[i] - pa[i]) * s;
    } else {
        const double half = std::acos(std::min(1.0, dot)), sn = std::sin(half);
        for (size_t i = 0; i < 4; i++) q[i] = pa[i] * std::sin((1 - s) * half) / sn + pb[i] * std::sin(s * half) / sn;
    }
    const double len = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    for (double& v : q) v /= len;
    const Mat3 sa = mul(ra, transpose(qa)), sb = mul(rb, transpose(qb));
    Mat3 st{};
    for (size_t i = 0; i < 3; i++)
        for (size_t j = 0; j < 3; j++) st[i][j] = sa[i][j] + (sb[i][j] - sa[i][j]) * s;
    const Mat3 r = mul(st, from_quat(q));
    // The point looked at drawn straight ahead at its depth: p r + t = (0, 0, depth).
    const std::array<double, 3> pr = vec_mul(p, r);
    Camera c;
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++) c.r[i][j] = r[size_t(i)][size_t(j)];
    c.t[0] = -pr[0], c.t[1] = -pr[1], c.t[2] = depth - pr[2];
    return c;
}

void view_from(const Camera& game, const Camera& want, double rot[3][3], double move[3]) {
    Mat3 gi;
    if (!invert(to_mat3(game.r), gi)) {
        for (int i = 0; i < 3; i++) {
            for (int j = 0; j < 3; j++) rot[i][j] = i == j;
            move[i] = 0;
        }
        return;
    }
    // p game rot + move = p want: rot = game.r^-1 want.r, move = want.t - game.t rot.
    const Mat3 r = mul(gi, to_mat3(want.r));
    const std::array<double, 3> gt = vec_mul({game.t[0], game.t[1], game.t[2]}, r);
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) rot[i][j] = r[size_t(i)][size_t(j)];
        move[i] = want.t[i] - gt[size_t(i)];
    }
}

}  // namespace ntr::gx
