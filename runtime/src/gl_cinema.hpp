// Cinema effects on the finished 3D picture, before engine A composites it with its 2D (so dialogue text and the HUD
// stay on top): black bars above and below, and a depth of field focused on what is in the middle of the picture
// (OpenGL renderer: it needs the depth buffer). Run from the 3D renderers' end (FfccPost3DHook, third_party/CMakeLists.txt).
#pragma once

#include <cstdint>

namespace ntr {

class GlCinema {
public:
    GlCinema() = default;
    GlCinema(const GlCinema&) = delete;
    GlCinema& operator=(const GlCinema&) = delete;
    ~GlCinema();  // needs the GL context current

    // 0 off, 1 in cutscenes (the game's HUD gone), 2 always.
    int bars_mode = 0, dof_mode = 0;

    // Once per emulated frame: moves the bars and the blur towards what they should be (in or out over half a
    // second). True while they change: the 3D must be drawn again even if the game's scene did not change.
    bool frame(bool cutscene);
    bool active() const { return bars_ > 0 || dof_ > 0; }

    // The hook: the 3D picture in `color` (its depth in `depth`, or 0), `w` x `h` pixels.
    void post(unsigned color, unsigned depth, int w, int h, int scale);
    // The GL context was made again (another renderer): its objects are gone, make them again when next needed.
    void forget() { program_ = vao_ = fb_ = copy_fb_ = copy_tex_ = 0, w_ = h_ = 0, failed_ = false; }

private:
    void release();
    bool ensure(int w, int h);

    float bars_ = 0, dof_ = 0;  // 0 to 1: how far in
    unsigned program_ = 0, vao_ = 0, fb_ = 0, copy_fb_ = 0, copy_tex_ = 0;
    int w_ = 0, h_ = 0;
    bool failed_ = false;
};

}  // namespace ntr
