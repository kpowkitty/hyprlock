#include "VideoPlayer.hpp"
#include "../helpers/Log.hpp"

#ifdef WITH_VIDEO

#include "Renderer.hpp"
#include "../core/Egl.hpp"
#include "../core/hyprlock.hpp"
#include "../helpers/MiscFunctions.hpp"
#include <array>
#include <chrono>
#include <filesystem>
#include <system_error>
#include <utility>
#include <GLES3/gl32.h>
#include <mpv/client.h>
#include <mpv/render.h>
#include <mpv/render_gl.h>

// mpv expects default OpenGL state, except for dithering which it turns off
static void setDefaultGLState() {
    glDisable(GL_BLEND);
    glDisable(GL_DITHER);
    glUseProgram(0);
    glActiveTexture(GL_TEXTURE0);
}

// Back to what CRenderer::renderLock sets, mpv doesn't restore these
static void restoreGLState(const Vector2D& size) {
    glViewport(0, 0, size.x, size.y);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glEnable(GL_BLEND);
    glEnable(GL_DITHER);
}

static void* getProcAddress(void*, const char* name) {
    return reinterpret_cast<void*>(eglGetProcAddress(name));
}

CVideoPlayer::CVideoPlayer() : m_mpv(nullptr, mpv_terminate_destroy), m_renderContext(nullptr, mpv_render_context_free) {
    ;
}

CVideoPlayer::~CVideoPlayer() {
    stop();
}

void CVideoPlayer::load(const std::string& path, const std::string& outputPort, const Vector2D& size, FrameCallback postProcess) {
    stop();

    if (path.empty())
        return;

    m_outputPort  = outputPort;
    m_size        = size;
    m_postProcess = std::move(postProcess);

    const auto      PATH = absolutePath(path, "");

    std::error_code ec;
    if (!std::filesystem::is_regular_file(PATH, ec)) {
        Log::logger->log(Log::ERR, "[video] {} is not a file", PATH);
        return;
    }

    m_active = initPlayer() && initRenderContext() && loadFile(PATH);

    if (!m_active)
        stop();
}

void CVideoPlayer::stop() {
    m_active   = false;
    m_playing  = false;
    m_rendered = false;

    if (!m_mpv)
        return;

    mpv_set_wakeup_callback(m_mpv.get(), nullptr, nullptr);

    // The context is not current anymore if all outputs are gone
    if (eglGetCurrentContext() == EGL_NO_CONTEXT)
        g_pEGL->makeCurrent(nullptr);

    if (m_renderContext)
        mpv_render_context_set_update_callback(m_renderContext.get(), nullptr, nullptr);

    // mpv requires this order
    m_renderContext.reset();
    m_mpv.reset();

    m_frame.destroyBuffer();
}

bool CVideoPlayer::initPlayer() {
    m_mpv.reset(mpv_create());
    if (!m_mpv) {
        Log::logger->log(Log::ERR, "[video] Failed to create an mpv instance");
        return false;
    }

    static constexpr std::array<std::pair<const char*, const char*>, 11> OPTIONS = {{
        {"vo", "libmpv"},
        {"hwdec", "auto-safe"},
        {"loop-file", "inf"},
        {"image-display-duration", "inf"},
        {"panscan", "1.0"}, // crop to fill
        {"aid", "no"},
        {"sid", "no"},
        {"osd-level", "0"},
        {"load-scripts", "no"},
        {"ytdl", "no"},
        {"video-timing-offset", "0"},
    }};

    for (const auto& [name, value] : OPTIONS) {
        if (const int RET = mpv_set_option_string(m_mpv.get(), name, value); RET < 0)
            Log::logger->log(Log::WARN, "[video] Failed to set mpv option {}={}: {}", name, value, mpv_error_string(RET));
    }

    if (const int RET = mpv_initialize(m_mpv.get()); RET < 0) {
        Log::logger->log(Log::ERR, "[video] Failed to initialize mpv: {}", mpv_error_string(RET));
        return false;
    }

    mpv_request_log_messages(m_mpv.get(), "error");
    mpv_set_wakeup_callback(m_mpv.get(), onMpvUpdate, this);

    return true;
}

bool CVideoPlayer::initRenderContext() {
    mpv_opengl_init_params glParams = {
        .get_proc_address     = getProcAddress,
        .get_proc_address_ctx = nullptr,
    };

    std::array<mpv_render_param, 4> params = {{
        {MPV_RENDER_PARAM_API_TYPE, const_cast<char*>(MPV_RENDER_API_TYPE_OPENGL)},
        {MPV_RENDER_PARAM_OPENGL_INIT_PARAMS, &glParams},
        {MPV_RENDER_PARAM_WL_DISPLAY, g_pHyprlock->getDisplay()}, // for hardware decoding
        {MPV_RENDER_PARAM_INVALID, nullptr},
    }};

    mpv_render_context*             context = nullptr;

    setDefaultGLState();
    const int RET = mpv_render_context_create(&context, m_mpv.get(), params.data());
    restoreGLState(m_size);

    if (RET < 0) {
        Log::logger->log(Log::ERR, "[video] Failed to create an mpv render context: {}", mpv_error_string(RET));
        return false;
    }

    m_renderContext.reset(context);
    mpv_render_context_set_update_callback(m_renderContext.get(), onMpvUpdate, this);

    return true;
}

bool CVideoPlayer::loadFile(const std::string& path) {
    std::array<const char*, 3> command = {"loadfile", path.c_str(), nullptr};

    // The render thread must not wait for mpv, so this has to be async
    if (const int RET = mpv_command_async(m_mpv.get(), 0, command.data()); RET < 0) {
        Log::logger->log(Log::ERR, "[video] Failed to load {}: {}", path, mpv_error_string(RET));
        return false;
    }

    return true;
}

void CVideoPlayer::onMpvUpdate(void* data) {
    static_cast<const CVideoPlayer*>(data)->scheduleRender();
}

// Called from mpv threads, where calling into mpv or rendering is not allowed
void CVideoPlayer::scheduleRender() const {
    g_pHyprlock->addTimer(
        std::chrono::milliseconds(0),
        [port = m_outputPort](auto, auto) {
            if (!g_pHyprlock->isTerminating())
                g_pHyprlock->renderOutput(port);
        },
        nullptr);
}

void CVideoPlayer::processEvents() {
    while (m_active) {
        const auto* EVENT = mpv_wait_event(m_mpv.get(), 0);

        switch (EVENT->event_id) {
            case MPV_EVENT_NONE: return;
            case MPV_EVENT_PLAYBACK_RESTART: m_playing = true; break;
            case MPV_EVENT_SHUTDOWN: m_active = false; break;
            case MPV_EVENT_COMMAND_REPLY: {
                if (EVENT->error >= 0)
                    break;

                Log::logger->log(Log::ERR, "[video] Failed to load: {}", mpv_error_string(EVENT->error));
                m_active = false;
                break;
            }
            case MPV_EVENT_END_FILE: {
                const auto* END = static_cast<const mpv_event_end_file*>(EVENT->data);
                if (END->reason != MPV_END_FILE_REASON_ERROR)
                    break;

                Log::logger->log(Log::ERR, "[video] Playback failed: {}", mpv_error_string(END->error));
                m_active = false;
                break;
            }
            case MPV_EVENT_LOG_MESSAGE: {
                const auto* MESSAGE = static_cast<const mpv_event_log_message*>(EVENT->data);
                Log::logger->log(Log::ERR, "[video] {}: {}", MESSAGE->prefix, MESSAGE->text);
                break;
            }
            default: break;
        }
    }
}

void CVideoPlayer::renderNextFrame() {
    if (!(mpv_render_context_update(m_renderContext.get()) & MPV_RENDER_UPDATE_FRAME))
        return;

    if (!m_frame.isAllocated())
        m_frame.alloc(m_size.x, m_size.y);

    mpv_opengl_fbo fbo = {
        .fbo             = static_cast<int>(m_frame.m_iFb),
        .w               = static_cast<int>(m_size.x),
        .h               = static_cast<int>(m_size.y),
        .internal_format = 0,
    };
    int                             flipY              = 0;
    int                             blockForTargetTime = 0;

    std::array<mpv_render_param, 4> params = {{
        {MPV_RENDER_PARAM_OPENGL_FBO, &fbo},
        {MPV_RENDER_PARAM_FLIP_Y, &flipY},
        {MPV_RENDER_PARAM_BLOCK_FOR_TARGET_TIME, &blockForTargetTime},
        {MPV_RENDER_PARAM_INVALID, nullptr},
    }};

    g_pRenderer->pushFb(m_frame.m_iFb);

    setDefaultGLState();
    const int RET = mpv_render_context_render(m_renderContext.get(), params.data());
    restoreGLState(m_size);

    if (RET >= 0 && m_postProcess)
        m_postProcess(m_frame);

    g_pRenderer->popFb();

    if (RET < 0) {
        Log::logger->log(Log::ERR, "[video] Failed to render a frame: {}", mpv_error_string(RET));
        m_active = false;
        return;
    }

    m_rendered = true;
}

bool CVideoPlayer::draw() {
    processEvents();

    if (m_active)
        renderNextFrame();

    if (!m_active || !m_playing || !m_rendered)
        return false;

    g_pRenderer->renderTexture({0, 0, m_size.x, m_size.y}, m_frame.m_cTex, 1, 0);
    return true;
}

#else

CVideoPlayer::CVideoPlayer() : m_mpv(nullptr, nullptr), m_renderContext(nullptr, nullptr) {
    ;
}

CVideoPlayer::~CVideoPlayer() {
    ;
}

void CVideoPlayer::load(const std::string& path, const std::string& outputPort, const Vector2D& size, FrameCallback postProcess) {
    if (!path.empty())
        Log::logger->log(Log::WARN, "[video] Can't play {}, built without video support", path);
}

bool CVideoPlayer::draw() {
    return false;
}

#endif // WITH_VIDEO
