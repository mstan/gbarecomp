// Runs the unmodified upstream shaders in third_party/xbr/upstream and
// third_party/scalefx/upstream through OpenGL and writes the reference
// pictures used by pixel_filter_test.cpp.
// Usage: pixel_filter_reference <engine root> <output directory> [input.ppm ...]
// Pictures named on the command line are filtered as well, for comparisons.
// Each pass follows the upstream preset: nearest sampling, ScaleFX passes 0
// and 1 into 32-bit float targets, 2 and 3 into eight-bit targets. Lookups
// clamp to the picture border, as the ports do.
#include "test_images.h"
#include <SDL.h>
#include <SDL_opengl.h>
#include <SDL_opengl_glext.h>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>

using pixel_filter_test::Image;

[[noreturn]] static void fail(const std::string& text) {
    std::fprintf(stderr, "pixel_filter_reference: %s\n", text.c_str());
    std::exit(1);
}
static std::string read(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) fail("cannot read " + path);
    return {std::istreambuf_iterator<char>(file), {}};
}

#define GL_CALLS(X) X(PFNGLCREATESHADERPROC, CreateShader) X(PFNGLSHADERSOURCEPROC, ShaderSource) \
    X(PFNGLCOMPILESHADERPROC, CompileShader) X(PFNGLGETSHADERIVPROC, GetShaderiv) \
    X(PFNGLGETSHADERINFOLOGPROC, GetShaderInfoLog) X(PFNGLCREATEPROGRAMPROC, CreateProgram) \
    X(PFNGLATTACHSHADERPROC, AttachShader) X(PFNGLLINKPROGRAMPROC, LinkProgram) \
    X(PFNGLGETPROGRAMIVPROC, GetProgramiv) X(PFNGLUSEPROGRAMPROC, UseProgram) \
    X(PFNGLGETATTRIBLOCATIONPROC, GetAttribLocation) X(PFNGLGETUNIFORMLOCATIONPROC, GetUniformLocation) \
    X(PFNGLVERTEXATTRIBPOINTERPROC, VertexAttribPointer) X(PFNGLENABLEVERTEXATTRIBARRAYPROC, EnableVertexAttribArray) \
    X(PFNGLDISABLEVERTEXATTRIBARRAYPROC, DisableVertexAttribArray) X(PFNGLUNIFORM2FPROC, Uniform2f) \
    X(PFNGLUNIFORM1IPROC, Uniform1i) X(PFNGLUNIFORMMATRIX4FVPROC, UniformMatrix4fv) \
    X(PFNGLGENFRAMEBUFFERSPROC, GenFramebuffers) X(PFNGLBINDFRAMEBUFFERPROC, BindFramebuffer) \
    X(PFNGLFRAMEBUFFERTEXTURE2DPROC, FramebufferTexture2D) X(PFNGLCHECKFRAMEBUFFERSTATUSPROC, CheckFramebufferStatus)
#define DECLARE(type, name) static type p##name;
GL_CALLS(DECLARE)
static PFNGLACTIVETEXTUREPROC pActiveTexture;

static GLuint program(const std::string& path) {
    const std::string source = read(path);
    const std::size_t line = source.find('\n') + 1;  // after #version
    const GLuint result = pCreateProgram();
    for (const auto& [stage, define] : {std::pair{GL_VERTEX_SHADER, "#define VERTEX\n"},
                                        std::pair{GL_FRAGMENT_SHADER, "#define FRAGMENT\n"}}) {
        const std::string text = source.substr(0, line) + define + source.substr(line);
        const char* data = text.c_str();
        const GLuint shader = pCreateShader(GLenum(stage));
        pShaderSource(shader, 1, &data, nullptr);
        pCompileShader(shader);
        GLint ok = 0;
        pGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char log[2048] = {};
            pGetShaderInfoLog(shader, sizeof log, nullptr, log);
            fail(path + ": " + log);
        }
        pAttachShader(result, shader);
    }
    pLinkProgram(result);
    GLint ok = 0;
    pGetProgramiv(result, GL_LINK_STATUS, &ok);
    if (!ok) fail(path + ": link failed");
    return result;
}

static GLuint texture(GLint format, unsigned width, unsigned height, const void* rgb) {
    GLuint id = 0;
    glGenTextures(1, &id);
    glBindTexture(GL_TEXTURE_2D, id);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, format, GLsizei(width), GLsizei(height), 0, GL_RGB, GL_UNSIGNED_BYTE, rgb);
    for (GLenum axis : {GL_TEXTURE_WRAP_S, GL_TEXTURE_WRAP_T}) glTexParameteri(GL_TEXTURE_2D, axis, GL_CLAMP_TO_EDGE);
    for (GLenum axis : {GL_TEXTURE_MIN_FILTER, GL_TEXTURE_MAG_FILTER}) glTexParameteri(GL_TEXTURE_2D, axis, GL_NEAREST);
    return id;
}

// Draws one pass over the whole target; texture row 0 is the top picture row.
static GLuint pass(GLuint shader, GLint format, unsigned width, unsigned height, unsigned scale,
                   GLuint source, const char* extra_name, GLuint extra) {
    const GLuint target = texture(format, width * scale, height * scale, nullptr);
    pFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, target, 0);
    if (pCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) fail("framebuffer format");
    glViewport(0, 0, GLsizei(width * scale), GLsizei(height * scale));
    pUseProgram(shader);
    static const float identity[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    static const float position[16] = {-1, -1, 0, 1, 1, -1, 0, 1, -1, 1, 0, 1, 1, 1, 0, 1};
    static const float coordinate[16] = {0, 0, 0, 1, 1, 0, 0, 1, 0, 1, 0, 1, 1, 1, 0, 1};
    pUniformMatrix4fv(pGetUniformLocation(shader, "MVPMatrix"), 1, GL_FALSE, identity);
    for (const char* name : {"TextureSize", "InputSize"})
        pUniform2f(pGetUniformLocation(shader, name), float(width), float(height));
    pUniform2f(pGetUniformLocation(shader, "OutputSize"), float(width * scale), float(height * scale));
    pActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, extra);
    if (extra_name) pUniform1i(pGetUniformLocation(shader, extra_name), 1);
    pActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, source);
    for (const char* name : {"Texture", "decal"}) pUniform1i(pGetUniformLocation(shader, name), 0);
    const GLint vertex = pGetAttribLocation(shader, "VertexCoord"), uv = pGetAttribLocation(shader, "TexCoord");
    pVertexAttribPointer(GLuint(vertex), 4, GL_FLOAT, GL_FALSE, 0, position);
    pVertexAttribPointer(GLuint(uv), 4, GL_FLOAT, GL_FALSE, 0, coordinate);
    pEnableVertexAttribArray(GLuint(vertex));
    pEnableVertexAttribArray(GLuint(uv));
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    pDisableVertexAttribArray(GLuint(vertex));
    pDisableVertexAttribArray(GLuint(uv));
    return target;
}

static void write(const std::string& path, unsigned width, unsigned height) {
    std::vector<std::uint8_t> rgb(std::size_t(width) * height * 3);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, GLsizei(width), GLsizei(height), GL_RGB, GL_UNSIGNED_BYTE, rgb.data());
    if (glGetError() != GL_NO_ERROR) fail("OpenGL error while making " + path);
    std::ofstream file(path, std::ios::binary);
    file << "P6\n" << width << ' ' << height << "\n255\n";
    file.write(reinterpret_cast<const char*>(rgb.data()), std::streamsize(rgb.size()));
    if (!file) fail("cannot write " + path);
}

int main(int argc, char** argv) {
    if (argc < 3) fail("usage: pixel_filter_reference <engine root> <output directory> [input.ppm ...]");
    const std::string root = std::string(argv[1]) + "/third_party/", out = std::string(argv[2]) + "/";
    if (SDL_Init(SDL_INIT_VIDEO) != 0) fail(SDL_GetError());
    SDL_Window* window = SDL_CreateWindow("reference", 0, 0, 16, 16, SDL_WINDOW_OPENGL | SDL_WINDOW_HIDDEN);
    SDL_GLContext context = window ? SDL_GL_CreateContext(window) : nullptr;
    if (!context) fail(SDL_GetError());
#define LOAD(type, name) p##name = reinterpret_cast<type>(SDL_GL_GetProcAddress("gl" #name)); \
    if (!p##name) fail("missing gl" #name);
    GL_CALLS(LOAD)
    LOAD(PFNGLACTIVETEXTUREPROC, ActiveTexture)
    std::printf("OpenGL %s, %s\n", glGetString(GL_VERSION), glGetString(GL_RENDERER));
    GLuint framebuffer = 0;
    pGenFramebuffers(1, &framebuffer);
    pBindFramebuffer(GL_FRAMEBUFFER, framebuffer);

    const GLuint xbr = program(root + "xbr/upstream/xbr-lv2.glsl");
    GLuint sfx[5];
    for (int i = 0; i < 5; ++i)
        sfx[i] = program(root + "scalefx/upstream/scalefx-pass" + std::to_string(i) + ".glsl");
    std::vector<Image> images = {pixel_filter_test::shapes(), pixel_filter_test::dither(),
                                 pixel_filter_test::gradients()};
    for (int i = 3; i < argc; ++i) {
        std::ifstream file(argv[i], std::ios::binary);
        std::string magic; unsigned w = 0, h = 0, depth = 0;
        file >> magic >> w >> h >> depth;
        file.get();
        Image image = pixel_filter_test::blank("input", w, h);
        file.read(reinterpret_cast<char*>(image.rgb.data()), std::streamsize(image.rgb.size()));
        if (!file || magic != "P6" || depth != 255) fail(std::string("bad picture ") + argv[i]);
        images.push_back(std::move(image));
    }
    int extra = 0;
    for (const Image& image : images) {
        const unsigned w = image.width, h = image.height;
        const std::string name = std::string(image.name) +
            (std::string(image.name) == "input" ? std::to_string(extra++) : "") + ".ppm";
        const GLuint source = texture(GL_RGB8, w, h, image.rgb.data());
        pass(xbr, GL_RGBA8, w, h, 4, source, nullptr, 0);
        write(out + "xbr-" + name, w * 4, h * 4);
        const GLuint metric = pass(sfx[0], GL_RGBA32F, w, h, 1, source, nullptr, 0);
        const GLuint corner = pass(sfx[1], GL_RGBA32F, w, h, 1, metric, nullptr, 0);
        const GLuint edges = pass(sfx[2], GL_RGBA8, w, h, 1, corner, "PassPrev2Texture", metric);
        const GLuint tags = pass(sfx[3], GL_RGBA8, w, h, 1, edges, nullptr, 0);
        pass(sfx[4], GL_RGBA8, w, h, 3, tags, "PassPrev5Texture", source);
        write(out + "scalefx-" + name, w * 3, h * 3);
    }
    SDL_GL_DeleteContext(context);
    SDL_DestroyWindow(window);
    SDL_Quit();
}
