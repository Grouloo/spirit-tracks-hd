#include "gl_cinema.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

#include "OpenGLSupport.h"
#include "runtime_internal.hpp"

namespace ntr {

namespace {

#ifdef __ANDROID__
constexpr const char* kHeader = "#version 300 es\nprecision highp float;\nprecision highp sampler2D;\n";
#else
constexpr const char* kHeader = "#version 330 core\n";
#endif

// A triangle over the whole picture.
constexpr const char* kVertex = R"(
out vec2 uv;
void main() {
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    uv = p;
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";

// Depth of field: the point in focus is the nearest of nine depths around the middle of the picture (what the camera
// looks at: the train, Link). The game draws with the DS's w-buffer: the depth goes with the distance, so
// |1 - focus / d| is how far out of focus a pixel is (thin lens: |w - w_focus| / w). The blur gathers 24 taps on a spiral, each only if its
// own blur reaches this pixel (a sharp subject does not smear over the background behind it), and only the 3D's own
// pixels (alpha 0 is no 3D there). The alpha is the pixel's own: the 2D compositor uses it. Then the bars.
constexpr const char* kFragment = R"(
in vec2 uv;
out vec4 color;
uniform sampler2D uColor;
uniform sampler2D uDepth;
uniform vec2 uTexel;
uniform float uRadius;   // the largest blur, in pixels (0: none)
uniform float uBar;      // each bar's height, as a fraction of the picture
uniform int uHasDepth;
uniform int uDebug;      // (ST_DOF_DEBUG: shows how out of focus each pixel is, white = most)

float coc(float d, float focus) {
    if (d >= 0.99999) return 1.0;  // (nothing drawn: the far plane)
    return clamp(abs(1.0 - focus / max(d, 1e-6)) * 1.6 - 0.12, 0.0, 1.0);
}

void main() {
    if (uv.y < uBar || uv.y > 1.0 - uBar) {
        color = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    vec4 c = texture(uColor, uv);
    if (uRadius <= 0.0 || uHasDepth == 0) {
        color = c;
        return;
    }
    float focus = 1.0;
    for (int y = -1; y <= 1; y++)
        for (int x = -1; x <= 1; x++)
            focus = min(focus, texture(uDepth, vec2(0.5 + float(x) * 0.06, 0.55 + float(y) * 0.08)).r);
    float own = coc(texture(uDepth, uv).r, focus);
    if (uDebug != 0) {
        float d = texture(uDepth, uv).r;
        color = uDebug == 1 ? vec4(vec3(own), 1.0) : uDebug == 2 ? vec4(d, fract(d * 16.0), fract(d * 256.0), 1.0)
                                                  : vec4(vec3(focus), 1.0);
        return;
    }
    if (own * uRadius < 0.5) {  // (in focus: as it is)
        color = c;
        return;
    }
    vec3 sum = c.rgb * max(c.a, 0.001);
    float weight = max(c.a, 0.001);
    const float golden = 2.39996323;
    for (int i = 1; i <= 24; i++) {
        float t = sqrt(float(i) / 24.0);
        float a = float(i) * golden;
        vec2 o = vec2(cos(a), sin(a)) * t * uRadius * own;
        vec2 p = uv + o * uTexel;
        vec4 s = texture(uColor, p);
        float sc = coc(texture(uDepth, p).r, focus);
        float reach = clamp(sc * uRadius - length(o) + 1.0, 0.0, 1.0);
        float w = reach * step(0.002, s.a);
        sum += s.rgb * w;
        weight += w;
    }
    color = vec4(sum / weight, c.a);
}
)";

GLuint compile(GLenum type, const char* body) {
    const GLuint s = glCreateShader(type);
    const char* parts[2] = {kHeader, body};
    glShaderSource(s, 2, parts, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char msg[1024] = {};
        glGetShaderInfoLog(s, sizeof msg, nullptr, msg);
        log("cinema: shader: %s\n", msg);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

}  // namespace

GlCinema::~GlCinema() { release(); }

void GlCinema::release() {
    if (program_) glDeleteProgram(program_);
    if (vao_) glDeleteVertexArrays(1, &vao_);
    if (fb_) glDeleteFramebuffers(1, &fb_);
    if (copy_fb_) glDeleteFramebuffers(1, &copy_fb_);
    if (copy_tex_) glDeleteTextures(1, &copy_tex_);
    program_ = vao_ = fb_ = copy_fb_ = copy_tex_ = 0;
    w_ = h_ = 0;
}

bool GlCinema::frame(bool cutscene) {
    const auto want = [&](int mode) { return mode == 2 || (mode == 1 && cutscene) ? 1.0f : 0.0f; };
    const float step = 1.0f / 30.0f;  // (half a second in or out)
    const float bars = bars_, dof = dof_;
    const auto toward = [&](float v, float to) { return v < to ? std::min(to, v + step) : std::max(to, v - step); };
    bars_ = toward(bars_, want(bars_mode));
    dof_ = toward(dof_, want(dof_mode));
    return bars_ != bars || dof_ != dof;
}

bool GlCinema::ensure(int w, int h) {
    if (failed_) return false;
    if (!program_) {
        const GLuint vs = compile(GL_VERTEX_SHADER, kVertex), fs = compile(GL_FRAGMENT_SHADER, kFragment);
        if (!vs || !fs) {
            failed_ = true;
            return false;
        }
        program_ = glCreateProgram();
        glAttachShader(program_, vs);
        glAttachShader(program_, fs);
        glLinkProgram(program_);
        glDeleteShader(vs);
        glDeleteShader(fs);
        GLint ok = 0;
        glGetProgramiv(program_, GL_LINK_STATUS, &ok);
        if (!ok) {
            log("cinema: the shader did not link\n");
            failed_ = true;
            return false;
        }
        glGenVertexArrays(1, &vao_);
        glGenFramebuffers(1, &fb_);
        glGenFramebuffers(1, &copy_fb_);
    }
    if (w != w_ || h != h_) {
        if (copy_tex_) glDeleteTextures(1, &copy_tex_);
        glGenTextures(1, &copy_tex_);
        glBindTexture(GL_TEXTURE_2D, copy_tex_);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        w_ = w, h_ = h;
    }
    return true;
}

void GlCinema::post(unsigned color, unsigned depth, int w, int h, int scale) {
    if (!active() || w <= 0 || h <= 0) return;
    // The GL state the 3D renderer and the compositor after it rely on.
    GLint fb_draw = 0, fb_read = 0, program = 0, vao = 0, tex0 = 0, tex1 = 0, active_tex = 0, viewport[4] = {};
    GLint sampler0 = 0, sampler1 = 0;
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &fb_draw);
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &fb_read);
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
    glGetIntegerv(GL_ACTIVE_TEXTURE, &active_tex);
    glGetIntegerv(GL_VIEWPORT, viewport);
    glActiveTexture(GL_TEXTURE0);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex0);
    glGetIntegerv(GL_SAMPLER_BINDING, &sampler0);
    glActiveTexture(GL_TEXTURE1);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex1);
    glGetIntegerv(GL_SAMPLER_BINDING, &sampler1);
    const GLboolean depth_test = glIsEnabled(GL_DEPTH_TEST), stencil_test = glIsEnabled(GL_STENCIL_TEST),
                    blend = glIsEnabled(GL_BLEND), scissor = glIsEnabled(GL_SCISSOR_TEST);

    if (ensure(w, h)) {
        // The picture as it is, to read from while writing over it.
        glBindFramebuffer(GL_READ_FRAMEBUFFER, copy_fb_);
        glFramebufferTexture2D(GL_READ_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fb_);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, copy_tex_, 0);
        glDisable(GL_SCISSOR_TEST);
        glBlitFramebuffer(0, 0, w, h, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        // Back into the picture, through the effects.
        glBindFramebuffer(GL_FRAMEBUFFER, fb_);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
        const GLenum attachment = GL_COLOR_ATTACHMENT0;
        glDrawBuffers(1, &attachment);
        glViewport(0, 0, w, h);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_STENCIL_TEST);
        glDisable(GL_BLEND);
        glColorMaski(0, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glUseProgram(program_);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, copy_tex_);
        glBindSampler(0, 0);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, depth);
        glBindSampler(1, 0);
        glUniform1i(glGetUniformLocation(program_, "uColor"), 0);
        glUniform1i(glGetUniformLocation(program_, "uDepth"), 1);
        glUniform2f(glGetUniformLocation(program_, "uTexel"), 1.0f / float(w), 1.0f / float(h));
        // The bars: down to 2.39:1 (2:1 on a 4:3 picture), eased.
        const float aspect = float(w) / float(h), target = aspect >= 1.6f ? 2.39f : 2.0f;
        const float ease = bars_ * bars_ * (3 - 2 * bars_);
        glUniform1f(glGetUniformLocation(program_, "uBar"), std::max(0.0f, (1.0f - aspect / target) / 2) * ease);
        const float dof_ease = dof_ * dof_ * (3 - 2 * dof_);
        glUniform1f(glGetUniformLocation(program_, "uRadius"), depth ? 5.0f * float(std::max(scale, 1)) * dof_ease : 0.0f);
        glUniform1i(glGetUniformLocation(program_, "uHasDepth"), depth ? 1 : 0);
        static const int debug = std::getenv("ST_DOF_DEBUG") ? std::atoi(std::getenv("ST_DOF_DEBUG")) : 0;
        glUniform1i(glGetUniformLocation(program_, "uDebug"), debug);
        glBindVertexArray(vao_);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }

    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, GLuint(fb_draw));
    glBindFramebuffer(GL_READ_FRAMEBUFFER, GLuint(fb_read));
    glUseProgram(GLuint(program));
    glBindVertexArray(GLuint(vao));
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, GLuint(tex0));
    glBindSampler(0, GLuint(sampler0));
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, GLuint(tex1));
    glBindSampler(1, GLuint(sampler1));
    glActiveTexture(GLenum(active_tex));
    glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    if (depth_test) glEnable(GL_DEPTH_TEST);
    if (stencil_test) glEnable(GL_STENCIL_TEST);
    if (blend) glEnable(GL_BLEND);
    if (scissor) glEnable(GL_SCISSOR_TEST);
}

}  // namespace ntr
