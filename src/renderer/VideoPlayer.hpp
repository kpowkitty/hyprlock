#pragma once

#include "../helpers/Math.hpp"
#include "Framebuffer.hpp"
#include <functional>
#include <memory>
#include <string>

struct mpv_handle;
struct mpv_render_context;

// Plays a muted, looping video on an output via libmpv.
class CVideoPlayer {
  public:
    CVideoPlayer();
    ~CVideoPlayer();

    CVideoPlayer(const CVideoPlayer&)            = delete;
    CVideoPlayer(CVideoPlayer&&)                 = delete;
    CVideoPlayer& operator=(const CVideoPlayer&) = delete;
    CVideoPlayer& operator=(CVideoPlayer&&)      = delete;

    using FrameCallback = std::function<void(const CFramebuffer&)>;

    // postProcess is called once for each new frame and may modify it
    void load(const std::string& path, const std::string& outputPort, const Vector2D& size, FrameCallback postProcess);
    bool draw(); // returns whether there was a frame to draw

  private:
    void        stop();
    bool        initPlayer();
    bool        initRenderContext();
    bool        loadFile(const std::string& path);

    void        processEvents();
    void        renderNextFrame();

    static void onMpvUpdate(void* data);
    void        scheduleRender() const;

    std::unique_ptr<mpv_handle, void (*)(mpv_handle*)>                 m_mpv;
    std::unique_ptr<mpv_render_context, void (*)(mpv_render_context*)> m_renderContext;

    FrameCallback                                                      m_postProcess;
    CFramebuffer                                                       m_frame;
    std::string                                                        m_outputPort;
    Vector2D                                                           m_size;

    bool                                                               m_active   = false;
    bool                                                               m_playing  = false;
    bool                                                               m_rendered = false;
};
