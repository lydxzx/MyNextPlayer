// GL 视频 pass：FBO/缩放/色彩处理/probe/blit/主 render（自 gl_renderer.c 原样迁出，行为不变）。
#include "video/out/gl_renderer_internal.h"
#include "video/out/gl_shader_sources.h"
#include "video/out/gpu_api.h"
#include "util/mnp_log_c.h"

static int gl_ensure_fbo(GlRendererPriv* priv, int w, int h) {
    if (w <= 0 || h <= 0) {
        return 0;
    }
    if (priv->fbo_ && priv->fbo_w_ == w && priv->fbo_h_ == h) {
        return 1;
    }
    if (priv->fbo_tex_) {
        glDeleteTextures(1, &priv->fbo_tex_);
        priv->fbo_tex_ = 0;
    }
    if (priv->fbo_) {
        glDeleteFramebuffers(1, &priv->fbo_);
        priv->fbo_ = 0;
    }
    glGenTextures(1, &priv->fbo_tex_);
    glBindTexture(GL_TEXTURE_2D, priv->fbo_tex_);
    // 降分辨率的**中间层**用 RGB10_A2（同样是 4 字节/像素）而不是 RGBA8：
    // 半分辨率渲染后再放大回来时，中间层的 8-bit 截断会变成放大的条带。
    // 10-bit 源在中间层保持 10-bit，量化只发生在最终输出那一次。
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB10_A2, w, h, 0, GL_RGBA,
                 GL_UNSIGNED_INT_2_10_10_10_REV, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &priv->fbo_);
    glBindFramebuffer(GL_FRAMEBUFFER, priv->fbo_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           priv->fbo_tex_, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        MNP_LOGW_ERR("GL", "gl.fbo_incomplete target=downscale action=disable_render_scale");
        glDeleteFramebuffers(1, &priv->fbo_);
        glDeleteTextures(1, &priv->fbo_tex_);
        priv->fbo_ = 0;
        priv->fbo_tex_ = 0;
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        return 0;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    priv->fbo_w_ = w;
    priv->fbo_h_ = h;
    GL_LOGI("gl.fbo_ready target=downscale w=%d h=%d", w, h);
    return 1;
}

// 峰值估计的 probe 目标：64x36 RGBA8（PQ 信号 8-bit 足够估峰值）
// 注意：本函数在视频绘制的纹理/程序绑定**之后**被调用，必须完整保存/恢复
// 活动纹理单元、2D 绑定与 FBO 绑定——否则会把 Y/UV 纹理顶掉，且 probe 纹理
// 若还挂在采样单元上就成了"边采样边渲染"（实测输出 (0,255,0) 全绿）。
static int gl_ensure_probe_fb(GlRendererPriv* priv) {
    if (priv->probe_fbo_) return 1;
    if (priv->probe_failed_) return 0;
    GLint prev_unit = GL_TEXTURE0, prev_tex = 0, prev_fb = 0;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_unit);
    glActiveTexture(GL_TEXTURE7);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fb);
    glGenTextures(1, &priv->probe_tex_);
    glBindTexture(GL_TEXTURE_2D, priv->probe_tex_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, MNP_PEAK_EST_W, MNP_PEAK_EST_H,
                 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &priv->probe_fbo_);
    glBindFramebuffer(GL_FRAMEBUFFER, priv->probe_fbo_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           priv->probe_tex_, 0);
    int ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev_fb);
    glBindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
    glActiveTexture((GLenum)prev_unit);
    if (!ok) {
        MNP_LOGW_ERR("GL", "gl.fbo_incomplete target=peak_probe action=disable_peak_estimate");
        glDeleteFramebuffers(1, &priv->probe_fbo_);
        glDeleteTextures(1, &priv->probe_tex_);
        priv->probe_fbo_ = 0;
        priv->probe_tex_ = 0;
        priv->probe_failed_ = 1;
        return 0;
    }
    GL_LOGI("gl.fbo_ready target=peak_probe w=%d h=%d", MNP_PEAK_EST_W, MNP_PEAK_EST_H);
    return 1;
}

// 两遍 scaler 的资源：水平遍程序/VAO + (目标宽 × 源高) 中间层。
// 中间层用 RGB10_A2（10-bit，和 的中间层同一条教训：别落 8-bit）。
static int gl_ensure_hscale(GlRendererPriv* priv, int w, int h) {
    if (priv->hscale_failed_) return 0;
    if (!priv->hscale_prog_) {
        if (progbin_build(priv, "p3_hscale", vertex_shader_src, hscale_fragment_shader_src,
                          &priv->hscale_prog_) < 0 || !priv->hscale_prog_) {
            priv->hscale_failed_ = 1;
            priv->hscale_prog_ = 0;
            MNP_LOGW_ERR("GL", "gl.hscale_program_failed step=compile action=fallback_single_pass");
            return 0;
        }
        priv->h_uniform_tex_ = glGetUniformLocation(priv->hscale_prog_, "tex_y");
        priv->h_uniform_video_size_ = glGetUniformLocation(priv->hscale_prog_, "video_size");
        priv->h_uniform_tex_u_ = glGetUniformLocation(priv->hscale_prog_, "tex_u");
        priv->h_uniform_tex_v_ = glGetUniformLocation(priv->hscale_prog_, "tex_v");
        priv->h_uniform_tex_uv_ = glGetUniformLocation(priv->hscale_prog_, "tex_uv");
        priv->h_uniform_two_plane_ = glGetUniformLocation(priv->hscale_prog_, "two_plane");
        priv->h_uniform_bit_scale_ = glGetUniformLocation(priv->hscale_prog_, "bit_scale");
    }
    if (!priv->hscale_vao_) {
        static const float quad[] = {
            -1.0f, -1.0f, 0.0f, 0.0f,
             1.0f, -1.0f, 1.0f, 0.0f,
            -1.0f,  1.0f, 0.0f, 1.0f,
             1.0f,  1.0f, 1.0f, 1.0f,
        };
        glGenVertexArrays(1, &priv->hscale_vao_);
        glBindVertexArray(priv->hscale_vao_);
        glGenBuffers(1, &priv->hscale_vbo_);
        glBindBuffer(GL_ARRAY_BUFFER, priv->hscale_vbo_);
        glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (void*)0);
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float),
                              (void*)(2 * sizeof(float)));
        glBindVertexArray(0);
    }
    if (w <= 0 || h <= 0) return 0;
    if (priv->h_fbo_ && priv->h_w_ == w && priv->h_h_ == h) return 1;
    if (priv->h_tex_) { glDeleteTextures(1, &priv->h_tex_); priv->h_tex_ = 0; }
    if (priv->h_fbo_) { glDeleteFramebuffers(1, &priv->h_fbo_); priv->h_fbo_ = 0; }
    GLint prev_unit = GL_TEXTURE0, prev_tex = 0, prev_fb = 0;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_unit);
    glActiveTexture(GL_TEXTURE7);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fb);
    glGenTextures(1, &priv->h_tex_);
    glBindTexture(GL_TEXTURE_2D, priv->h_tex_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB10_A2, w, h, 0, GL_RGBA,
                 GL_UNSIGNED_INT_2_10_10_10_REV, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glGenFramebuffers(1, &priv->h_fbo_);
    glBindFramebuffer(GL_FRAMEBUFFER, priv->h_fbo_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           priv->h_tex_, 0);
    const int ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev_fb);
    glBindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
    glActiveTexture((GLenum)prev_unit);
    if (!ok) {
        MNP_LOGW_ERR("GL", "gl.fbo_incomplete target=2pass_intermediate action=fallback_single_pass");
        glDeleteFramebuffers(1, &priv->h_fbo_);
        glDeleteTextures(1, &priv->h_tex_);
        priv->h_fbo_ = 0;
        priv->h_tex_ = 0;
        priv->hscale_failed_ = 1;
        return 0;
    }
    priv->h_w_ = w;
    priv->h_h_ = h;
    GL_LOGI("gl.fbo_ready target=2pass_intermediate w=%d h=%d", w, h);
    return 1;
}

// 【W-⑫-b】烧机用的离屏 FBO：尺寸＝**当前绘制目标**（半分辨率时就是半分辨率），
// 重复遍只写到这里 ⇒ 填充量/带宽真实发生，可见画面一律不受影响。
// 只在 MNP_FILL_BURN>1 时分配（诊断路径，默认不占显存）。
static int gl_ensure_burn_fb(GlRendererPriv* priv, int w, int h) {
    if (w <= 0 || h <= 0) return 0;
    if (priv->burn_fb_ && priv->burn_w_ == w && priv->burn_h_ == h) return 1;
    // 与 gl_ensure_probe_fb 同口径：本函数可能由烧机调用点调用，随后还要继续
    // 使用视频 pass 的 FBO/纹理绑定；创建失败分支也不能把绑定留在 burn/默认目标。
    GLint prev_unit = GL_TEXTURE0, prev_tex = 0, prev_fb = 0;
    glGetIntegerv(GL_ACTIVE_TEXTURE, &prev_unit);
    glActiveTexture(GL_TEXTURE7);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev_tex);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fb);
    if (priv->burn_fb_) {
        glDeleteFramebuffers(1, &priv->burn_fb_);
        priv->burn_fb_ = 0;
    }
    if (priv->burn_tex_) {
        glDeleteTextures(1, &priv->burn_tex_);
        priv->burn_tex_ = 0;
    }
    glGenTextures(1, &priv->burn_tex_);
    glBindTexture(GL_TEXTURE_2D, priv->burn_tex_);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glGenFramebuffers(1, &priv->burn_fb_);
    glBindFramebuffer(GL_FRAMEBUFFER, priv->burn_fb_);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           priv->burn_tex_, 0);
    const int ok =
        glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev_fb);
    glBindTexture(GL_TEXTURE_2D, (GLuint)prev_tex);
    glActiveTexture((GLenum)prev_unit);
    if (!ok) {
        MNP_LOGW_ERR("GL", "gl.fbo_incomplete target=burn_diag action=skip_burn");
        glDeleteFramebuffers(1, &priv->burn_fb_);
        glDeleteTextures(1, &priv->burn_tex_);
        priv->burn_fb_ = 0;
        priv->burn_tex_ = 0;
        return 0;
    }
    priv->burn_w_ = w;
    priv->burn_h_ = h;
    MNP_LOGI_ERR("GL", "gl.fbo_ready target=burn_diag w=%d h=%d", w, h);
    return 1;
}

// 视频 pass 的 GPU 耗时测量：begin/end 包住"绘制到当前目标"这一段。
// 非阻塞回收：查询结果通常滞后几帧才可用，环里最多挂 8 个；拿不到就不发新查询，
// 绝不在这里 glFinish/glGetQueryObjectiv(阻塞版)——那会把异步管线变成同步等待，
// 为了"测得准"而把性能测没了是本末倒置。
static int video_pass_query_begin(GlRendererPriv* priv) {
    if (priv->dq_state_ == 0) {
        // MNP_GPU_TIMING=0 ⇒ 当作"这台机器没这条能力"。
        // 门禁拿它证明"量不到"读成 NA 而不是 0.0——没有这个开关，那条口径就只能在
        // 恰好没有 timer query 的机器上证，而那类机器上本来也没有别的判据可跑。
        const char* gt = mnp_env("MNP_GPU_TIMING");
        const int knob_off = (gt && strcmp(gt, "0") == 0);
        priv->dq_state_ = (!knob_off && gl_ext_supported("GL_ARB_timer_query")) ? 1 : -1;
        if (priv->dq_state_ == 1) glGenQueries(8, priv->dq_ids_);
        if (priv->dq_state_ == 1) {
            MNP_LOGD_ERR("GL", "gl.gpu_timing capability=available");
        } else if (knob_off) {
            MNP_LOGD_ERR("GL", "gl.gpu_timing capability=unavailable reason=MNP_GPU_TIMING_0");
        } else {
            MNP_LOGD_ERR("GL", "gl.gpu_timing capability=unavailable "
                         "reason=no_ARB_timer_query fallback=total_frame_ms");
        }
    }
    if (priv->dq_state_ != 1) {
        return 0;
    }
    if (priv->dq_pending_ >= 8) {
        // 环满 = 计时静默停表，读数不再更新却看不出来 ⇒ 说一次。
        // 与 D3D11 侧同一句话，两后端的行为要能用同一份日志形状核对。
        if (!priv->dq_stall_warned_) {
            priv->dq_stall_warned_ = 1;
            MNP_LOGW_ERR("GL", "gl.gpu_timing_ring_full pending=8 action=stop_gpums_update");
        }
        return 0;
    }
    glBeginQuery(GL_TIME_ELAPSED, priv->dq_ids_[priv->dq_write_]);
    priv->dq_write_ = (priv->dq_write_ + 1) % 8;
    priv->dq_pending_++;
    return 1;
}

static void video_pass_query_end(GlRendererPriv* priv) {
    glEndQuery(GL_TIME_ELAPSED);
}

// 回收必须**独立于**"本帧有没有开新查询"。原先它与 glEndQuery 写在同一支函数里，
// 调用点是 `if (dq) …end_collect(priv)` ⇒ 一旦环满（连续 8 帧结果没回来，负载高时是
// 可达的），dq_begin 返回 0 ⇒ 回收也不再执行 ⇒ 计时静默永久停止，读数停在最后一次
// 的均值或 0。D3D11 侧第一轮实测就是这个形状（222 帧全 0.0ms）。
static void video_pass_query_collect(GlRendererPriv* priv) {
    if (priv->dq_state_ != 1 || priv->dq_pending_ <= 0) {
        return;
    }
    const GLuint oldest = priv->dq_ids_[priv->dq_read_];
    GLuint ready = 0;
    glGetQueryObjectuiv(oldest, GL_QUERY_RESULT_AVAILABLE, &ready);
    if (!ready) {
        return;   // 还没回来：下一帧再试（不等）
    }
    GLuint64 ns = 0;   // 用 glext.h 的类型：LP64 下 GLuint64 是 unsigned long，不是 long long
    glGetQueryObjectui64v(oldest, GL_QUERY_RESULT, &ns);
    const double ms = (double)ns / 1e6;
    // 滑动均值（0.7/0.3）：单帧查询有噪声，而触发判定每 120 帧才看一次
    priv->dq_smooth_ms_ = priv->dq_samples_ == 0
                              ? ms
                              : priv->dq_smooth_ms_ * 0.7 + ms * 0.3;
    if (priv->dq_samples_ < 1000) priv->dq_samples_++;
    priv->dq_read_ = (priv->dq_read_ + 1) % 8;
    priv->dq_pending_--;
}

// 给上层读：最近若干帧"视频 pass GPU 耗时"的均值（ms）。
// 口径改成三态：<0 = 这台机器/这个后端没有这条能力，0 = 有但还没回收样本，
// >0 = 实测。原先两种情况都返回 0，于是"能力缺失"在日志里与"GPU 一点活没干"同形。
double gl_get_video_pass_ms(void* ctx) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;
    if (!priv || priv->dq_state_ == -1) {
        return -1.0;
    }
    if (priv->dq_state_ != 1 || priv->dq_samples_ == 0) {
        return 0.0;
    }
    return priv->dq_smooth_ms_;
}

// 【解码路径可观测】返回建上下文时缓存的 GL_RENDERER（含厂商与型号）。
// 不碰 GL 状态，任何线程任何时候可读；非 GL 路径返回空串。
const char* gl_get_renderer_name(void* ctx) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;
    return priv ? priv->renderer_name_ : "";
}

// 能力槽：GL 路径真的实现了半分辨率 FBO
int gl_render_scale_supported(void* ctx) {
    (void)ctx;
    return 1;
}

// 设置降分辨率除数（0=关，2=半分辨率）
void gl_set_render_scale(void* ctx, int divisor) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;
    if (divisor < 0) divisor = 0;
    if (divisor > 4) divisor = 4;
    if (divisor != 0 && divisor != 2) {
        divisor = 2;  // 当前仅实现半分辨率
    }
    if (priv->render_scale_ == divisor) {
        return;
    }
    priv->render_scale_ = divisor;
    GL_LOGI("gl.render_scale state=%s",
            divisor ? "half" : "full");
    if (divisor == 0 && priv->fbo_) {
        // 关闭即释放，避免长期占用 8MB+ 显存
        glDeleteTextures(1, &priv->fbo_tex_);
        glDeleteFramebuffers(1, &priv->fbo_);
        priv->fbo_tex_ = 0;
        priv->fbo_ = 0;
        priv->fbo_w_ = priv->fbo_h_ = 0;
    }
}

// 【渲染当前帧】
// ──gl_render 拆出的七段（只搬不改；8 缩进段剥 4 入函数体；
//   分支体的 draw_video=0 由 helper 局部量承接并 return，语义一致）──

static void render_compute_scale(GlRendererPriv* priv, int drawable_w, int drawable_h,
                                 float* out_x, float* out_y) {
    // 显示区尺寸 → 缩放比（lanczos 核宽按此定 taps；提前计算供 uniform 用）
    // 旧式 else 支把纵向显示高算成 scale_x / wa（窗口宽高比），
    // 窗口比视频窄/高（wa < va，fit 最常见）时纵比被高估成 dh/vh（> 真值），
    // lanczos 纵向 taps 偏小、linear-light 判据误触；stretch(mode 2) 在 wa > va
    // 时横比也错。统一改走 gpu_video_rect 导出，与 D3D11 的
    // vw/src_w、vh/src_h 同源同值（fill 结果逐式一致）。
    gpu_video_scale((float)drawable_w, (float)drawable_h,
                    (float)priv->width, (float)priv->height, priv->view_mode,
                    out_x, out_y);
}

static int render_setup_nv12_pass(GlRendererPriv* priv, GLuint plane_y, GLuint plane_uv,
                                  int uv_swap, int ten_bit, float scale_x, float scale_y) {
    int draw_video = 1;
    // 异步发射的双平面程序在此回收（驱动编译已结束或此处等完）
    if (gl_ensure_nv12_resolved(priv) < 0) draw_video = 0;
    glUseProgram(priv->shader_program_nv12);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, plane_y);
    glUniform1i(priv->uniform_y_nv12, 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, plane_uv);
    glUniform1i(priv->uniform_uv, 1);
    glUniform1f(priv->uniform_uv_swap, uv_swap ? 1.0f : 0.0f);
    // 矩阵 + 值域展开。bit_scale=1：P010 数据在 16-bit 高位，
    // R16/RG16 归一化后已与 8-bit 同域（与三平面 YUV420P10 的低位数据相反）
    gl_apply_colorspace_to(priv,
                           priv->uniform_yuv2rgb_nv12,
                           priv->uniform_y_off_nv12, priv->uniform_y_scale_nv12,
                           priv->uniform_c_off_nv12, priv->uniform_c_scale_nv12,
                           priv->uniform_bit_scale_nv12,
                           ten_bit, 1.0f);
    // 亮度锐化（MNP_SHARP，0=关）+ lanczos 放大
    gl_apply_postprocess(priv, priv->uniform_y_texel_nv12, priv->uniform_sharpen_nv12);
    gl_apply_scale(priv, priv->uniform_scale_lanczos_nv12, priv->uniform_video_size_nv12,
                   priv->uniform_scale_ratio_nv12, scale_x, scale_y);
    // HDR tone mapping
    gl_apply_tonemap(priv, priv->uniform_tonemap_nv12, priv->uniform_tonemap_peak_nv12,
                     priv->uniform_tm_curve_nv12);
    glUniform1i(priv->uniform_dither_nv12, priv->dither_enabled);
    {
        int ow = 0, oh = 0;
        priv->host.get_drawable_size(priv->host.impl, &ow, &oh);
        const int eff = (priv->chroma_cr_enabled &&
                           (priv->chroma_max_h <= 0 || oh <= priv->chroma_max_h)) ? 1 : 0;
        glUniform1i(priv->uniform_chroma_cr_nv12, eff);
    }
    glUniform1i(priv->uniform_deband_nv12, priv->deband_enabled);
    glUniform1i(priv->uniform_linear_light_nv12, priv->linear_light_enabled);
    {
        int ow = 0, oh = 0;
        priv->host.get_drawable_size(priv->host.impl, &ow, &oh);
        const int eff = (priv->scale_lanczos3_enabled &&
                           (priv->scale_max_h <= 0 || oh <= priv->scale_max_h)) ? 1 : 0;
        glUniform1i(priv->uniform_scale_lanczos3_nv12, eff);
    glUniform1i(priv->uniform_src_2020_nv12, priv->frame_color_space == MNP_CSP_BT2020 ? 1 : 0);
    glUniform1i(priv->uniform_gamut_mode_nv12, priv->gamut_mode_enabled);
    glUniform1i(priv->uniform_tex_hy_nv12, 3);
    glUniform1i(priv->uniform_scale_2pass_nv12, 0);   // 由 H pass 成功后置 1
    }
    return draw_video;
}

static int render_setup_yuv420p_pass(GlRendererPriv* priv, float scale_x, float scale_y) {
    int draw_video = 1;
    // 三平面程序首次要画 CPU 帧时才编译链接（省掉 init 期 266ms；
    // 硬解 NV12/P010 片源根本不走这条分支）。失败则本帧不画视频层。
    if (gl_ensure_yuv420p_program(priv) < 0) draw_video = 0;
    glUseProgram(priv->shader_program);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, priv->texture_y);
    glUniform1i(priv->uniform_y, 0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, priv->texture_u);
    glUniform1i(priv->uniform_u, 1);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, priv->texture_v);
    glUniform1i(priv->uniform_v, 2);
    // 矩阵 + 值域展开 + 位深对齐（yuv420p10le 低位数据 ×64；8-bit ×1.0）
    gl_apply_colorspace_to(priv,
                           priv->uniform_yuv2rgb,
                           priv->uniform_y_off, priv->uniform_y_scale,
                           priv->uniform_c_off, priv->uniform_c_scale,
                           priv->uniform_bit_scale,
                           priv->frame_is_10bit,
                           priv->frame_is_10bit ? 64.0f : 1.0f);
    // 亮度锐化（MNP_SHARP，0=关）+ lanczos 放大
    gl_apply_postprocess(priv, priv->uniform_y_texel, priv->uniform_sharpen);
    gl_apply_scale(priv, priv->uniform_scale_lanczos, priv->uniform_video_size,
                   priv->uniform_scale_ratio, scale_x, scale_y);
    // HDR tone mapping
    gl_apply_tonemap(priv, priv->uniform_tonemap, priv->uniform_tonemap_peak,
                     priv->uniform_tm_curve);
    glUniform1i(priv->uniform_dither, priv->dither_enabled);
    {
        int ow = 0, oh = 0;
        priv->host.get_drawable_size(priv->host.impl, &ow, &oh);
        const int eff = (priv->chroma_cr_enabled &&
                           (priv->chroma_max_h <= 0 || oh <= priv->chroma_max_h)) ? 1 : 0;
        glUniform1i(priv->uniform_chroma_cr, eff);
    }
    glUniform1i(priv->uniform_deband, priv->deband_enabled);
    glUniform1i(priv->uniform_linear_light, priv->linear_light_enabled);
    {
        int ow = 0, oh = 0;
        priv->host.get_drawable_size(priv->host.impl, &ow, &oh);
        const int eff = (priv->scale_lanczos3_enabled &&
                           (priv->scale_max_h <= 0 || oh <= priv->scale_max_h)) ? 1 : 0;
        glUniform1i(priv->uniform_scale_lanczos3, eff);
    glUniform1i(priv->uniform_src_2020, priv->frame_color_space == MNP_CSP_BT2020 ? 1 : 0);
    glUniform1i(priv->uniform_gamut_mode, priv->gamut_mode_enabled);
    glUniform1i(priv->uniform_tex_hy, 3);
    glUniform1i(priv->uniform_scale_2pass, 0);   // 由 H pass 成功后置 1
    }
    return draw_video;
}

static void render_letterbox_vbo(GlRendererPriv* priv, int drawable_w, int drawable_h) {
    GpuVideoRect r = gpu_video_rect(0.0f, 0.0f, (float)drawable_w, (float)drawable_h,
                                    (float)priv->width, (float)priv->height,
                                    priv->view_mode);
    const float left = 2.0f * r.x / drawable_w - 1.0f;
    const float right = 2.0f * (r.x + r.w) / drawable_w - 1.0f;
    const float top = 1.0f - 2.0f * r.y / drawable_h;
    const float bottom = 1.0f - 2.0f * (r.y + r.h) / drawable_h;
    
    // 动态更新顶点缓冲区
    GLfloat vertices[] = {
        left, bottom,   // 左下
        right, bottom,  // 右下
        right, top,     // 右上
        left, top       // 左上
    };
    
    glBindBuffer(GL_ARRAY_BUFFER, priv->vbo_vertices);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(vertices), vertices);
}

static void render_peak_est_probe(GlRendererPriv* priv, int two_plane) {
    // HDR 峰值估计：把视频 pass 缩到 64x36 再画一次（probe 分支只输出
    // 源 PQ 信号），同步读回 9KB 取 99.5 分位。只在 PQ 源 + 估计开启时做，45 帧一次。
    if (priv->peak_est_enabled && priv->frame_color_trc == MNP_TRC_PQ &&
        mnp_peak_est_due(&priv->peak_est) && gl_ensure_probe_fb(priv)) {
        GLint prev_fb = 0, prev_vp[4] = {0, 0, 0, 0};
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fb);
        glGetIntegerv(GL_VIEWPORT, prev_vp);
        GLint u_probe = two_plane ? priv->uniform_probe_nv12 : priv->uniform_probe;
        unsigned char px[MNP_PEAK_EST_W * MNP_PEAK_EST_H * 4];
        GLfloat prev_cc[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        glGetFloatv(GL_COLOR_CLEAR_VALUE, prev_cc);
        glBindFramebuffer(GL_FRAMEBUFFER, priv->probe_fbo_);
        glViewport(0, 0, MNP_PEAK_EST_W, MNP_PEAK_EST_H);
        // 非 16:9 内容时视频四边形盖不满 64x36（letterbox 条带不写），
        // 未初始化像素会进直方图 ⇒ 峰值虚高、整片被压暗。先清成黑（PQ 0）。
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glUniform1i(u_probe, 1);
        glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
        glUniform1i(u_probe, 0);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(0, 0, MNP_PEAK_EST_W, MNP_PEAK_EST_H, GL_RGBA, GL_UNSIGNED_BYTE, px);
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        // 诊断：MNP_PEAK_EST_DUMP=1 把 probe 采样图落成 PPM（排查估计值异常用）
        static int dump_wanted = -1;
        if (dump_wanted < 0) {
            const char* e = mnp_env("MNP_PEAK_EST_DUMP");
            dump_wanted = (e && e[0] && e[0] != '0');
        }
        if (dump_wanted && priv->peak_est.updates == 0) {
            char path[256];
            const char* tmp = getenv("TEMP");
            if (!tmp || !*tmp) tmp = ".";
            snprintf(path, sizeof(path), "%s/mnp_peak_probe_gl.ppm", tmp);
            FILE* f = fopen(path, "wb");
            if (f) {
                fprintf(f, "P6\n%d %d\n255\n", MNP_PEAK_EST_W, MNP_PEAK_EST_H);
                for (int i = 0; i < MNP_PEAK_EST_W * MNP_PEAK_EST_H; ++i)
                    fwrite(px + i * 4, 1, 3, f);
                fclose(f);
            }
        }
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev_fb);
        glViewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
        glClearColor(prev_cc[0], prev_cc[1], prev_cc[2], prev_cc[3]);
        const int first = priv->peak_est.updates == 0;
        const int changed = mnp_peak_est_feed(&priv->peak_est, px,
                                              MNP_PEAK_EST_W * MNP_PEAK_EST_H);
        if (changed) {
            if (first) {
                MNP_LOGI_OUT("GL", "gl.peak_estimate first_nits=%.0f sdr_white=%.3f",
                             priv->peak_est.peak_203 * 203.0f, priv->peak_est.peak_203);
            } else {
                GL_LOGI("gl.peak_estimate nits=%.0f sdr_white=%.3f",
                        priv->peak_est.peak_203 * 203.0f, priv->peak_est.peak_203);
            }
        }
    }
}

static void render_blit_scaled(GlRendererPriv* priv, int drawable_w, int drawable_h) {
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, drawable_w, drawable_h);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    // blit 程序首次用到时才编译；编译不了就关掉降分辨率，
    // 下一帧起视频直接画到默认 FB（本帧丢一帧黑，属可自愈的降级）
    if (gl_ensure_blit_program(priv) < 0) {
        priv->render_scale_ = 0;
    } else {
        glBindVertexArray(priv->blit_vao_);
        glUseProgram(priv->shader_blit_);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, priv->fbo_tex_);
        glUniform1i(priv->uniform_blit_tex_, 0);
        glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
    }
}

static int render_check_gl_fault(GlRendererPriv* priv, int render_count) {
    // 检查 OpenGL 错误
    GLenum err = glGetError();
    // 上下文丢失：驱动重置/强制重建后 GL 调用可能全部静默无效（黑屏无日志）。
    // 与 D3D11 的 Present 故障共用同一条出口：置故障，由管线停止并明确报错。
    if (err == GL_CONTEXT_LOST) {
        snprintf(priv->fault, sizeof(priv->fault), "GL_CONTEXT_LOST");
        priv->device_lost = 1;
        MNP_LOGE_ERR("GL", "gl.context_lost reason=GL_CONTEXT_LOST");
    } else if (err != GL_NO_ERROR && render_count <= 5) {
        MNP_LOGE_ERR("GL", "gl.render_error code=0x%x", err);
    }
    // 测试钩子：第 10 次 render 伪造上下文丢失（不需要真重置驱动）。
    static int fake_lost = -1;
    if (fake_lost < 0) {
        const char* s = mnp_env("MNP_FAKE_GL_LOST");
        fake_lost = (s && s[0] && s[0] != '0') ? 1 : 0;
    }
    static int fake_n = 0;
    if (fake_lost && ++fake_n == 10) {
        snprintf(priv->fault, sizeof(priv->fault), "fake GL context lost (test only)");
        priv->device_lost = 1;
        MNP_LOGE_ERR("GL", "gl.context_lost reason=fake_test_hook");
    }
    return err != GL_NO_ERROR || priv->device_lost ? -1 : 0;
}

int gl_render(void* ctx, int x, int y, int w, int h) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;

    static int render_ticked = 0;
    if (!render_ticked) {
        render_ticked = 1;
        mnp_startup_c_tick("gl_first_render");
    }

    // 【修复 2：暂停时不清屏，解决闪烁问题】
    // 注意：这个函数只在有新帧数据时调用，暂停时不会调用
    // 所以这里的 glClear 只在新帧渲染时执行，不会导致暂停闪烁

    static int render_count = 0;
    if (render_count < 3) {
        GL_LOGI("gl.render_frame n=%d viewport=%d,%d,%d,%d video=%dx%d",
                render_count + 1, x, y, w, h, priv->width, priv->height);
    }
    render_count++;

    // 【关键修复】获取实际的 drawable 大小（考虑 DPI 缩放）
    // 经宿主包查询（窗口系统负责 DPI）
    int drawable_w = w, drawable_h = h;
    if (priv->host.get_drawable_size && priv->host.impl) {
        priv->host.get_drawable_size(priv->host.impl, &drawable_w, &drawable_h);
    }

    // 降分辨率路径：视频 pass 渲染到半分辨率 FBO（同宽高比，
    // letterbox 顶点坐标不变），随后 blit 回默认 FB。字幕/OSD/进度由
    // 调用方在默认 FB 上绘制，不受影响。
    int target_w = drawable_w, target_h = drawable_h;
    GLuint target_fb = 0;
    if (priv->render_scale_ >= 2 &&
        gl_ensure_fbo(priv, drawable_w / priv->render_scale_,
                      drawable_h / priv->render_scale_)) {
        target_fb = priv->fbo_;
        target_w = priv->fbo_w_;
        target_h = priv->fbo_h_;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, target_fb);
    // 设置视口为实际的 drawable 大小
    glViewport(0, 0, target_w, target_h);

    // 显示区→缩放比计算迁至 render_compute_scale（lanczos 判据供 uniform 用）。
    float scale_x = 1.0f, scale_y = 1.0f;
    render_compute_scale(priv, drawable_w, drawable_h, &scale_x, &scale_y);

    // 【修复 2：暂停时不清屏，解决闪烁问题】
    if (!priv->paused) {
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
    }
    
    // 【关键修复】使用 VAO 和着色器（现代 OpenGL 标准方法）
    glBindVertexArray(priv->vao);

    // 【按格式分支】NV12/P010 双平面 / YUV420P 三平面
    // Windows D3D11VA interop：D3D 侧拆出的 Y/UV 两张映射纹理
    // 与 CPU 上传路径**共用同一个双平面程序**，仅纹理来源不同（已由
    // gl_interop_present 注册并锁定）。planar 格式无法直接注册（WGL interop
    // 只映射亮度面），故不再有单纹理 interop 变体。
    GLuint plane_y = priv->texture_y;
    GLuint plane_uv = priv->texture_uv;
    int two_plane = priv->frame_is_nv12;
    int ten_bit = priv->frame_is_10bit;
    int uv_swap = priv->uv_swap;
    int draw_video = 1;   // 三平面程序惰性编译失败时置 0（本帧只留清屏黑底）
#ifdef _WIN32
    if (priv->frame_is_interop && priv->interop_tex_y && priv->interop_tex_uv) {
        plane_y = priv->interop_tex_y;
        plane_uv = priv->interop_tex_uv;
        two_plane = 1;
        ten_bit = priv->frame_is_interop_10bit;
        uv_swap = 0;   // D3D11VA 色度恒 NV12 序（U 在前）
    }
#endif
    if (two_plane) {
        // 双平面 uniform 绑定段迁至 render_setup_nv12_pass（返回 0=程序未就绪，本帧不画视频层）。
        draw_video = render_setup_nv12_pass(priv, plane_y, plane_uv, uv_swap,
                                            ten_bit, scale_x, scale_y);
    } else {
        // 三平面 uniform 绑定段迁至 render_setup_yuv420p_pass（同上）。
        draw_video = render_setup_yuv420p_pass(priv, scale_x, scale_y);
    }

    // 视图模式顶点计算 + VBO 更新迁至 render_letterbox_vbo。
    render_letterbox_vbo(priv, drawable_w, drawable_h);

    // 绘制全屏四边形（4个顶点）
    // 【W-⑫-b 诊断】MNP_FILL_BURN=N：把视频 pass 的**同等代价**重复 N-1 遍，造出
    // "填充主导"。本机 drawable 最大 1728x972、又没有 4K 面板，用不到硬件也能把
    // "每像素单价"抬上去（≈慢 N 倍的 GPU）；`render_scale=2` 时重复遍跑在 1/4 像素的
    // 离屏 FBO 上 ⇒ 贵的 pass 总量真的缩到 1/4，可证 的"有效"分支可达
    //（即自证闭环不是变相禁用）。
    // 为什么必须画到**离屏 FBO**而不是直接重复 N 遍：实测重复写可见目标会改画面
    //（视频四边形在残留 GL_BLEND 状态下参与混合，叠 N 次不幂等，295 个像素不同），
    // 画面不可信的性能数字没有意义；而只关颜色写入的重复遍在这条栈上**一点都不花钱**
    //（b=48 与 b=1 整圈都是 22.7ms ⇒ 被烧掉的确实"是写"，不是着色器 ALU）。
    // ⚠ 边界：它不放大 present / 放大写出那两趟，真 4K 面板会把三者一起放大
    // ⇒ 本 knob 回答"贵的 pass 是否随 render_scale 一起缩"，不回答"半分辨率能不能救 present"。
    static int burn = -1;
    if (burn < 0) {
        const char* e = mnp_env("MNP_FILL_BURN");
        int n = (e && atoi(e) > 1) ? atoi(e) : 1;
        burn = (n > 64) ? 64 : n;
        if (burn > 1) {
            MNP_LOGI_ERR("GL", "gl.fill_burn enabled n=%d note=diagnostic_only", burn);
        }
    }
    if (draw_video) {
        // HDR 峰值估计 probe 段（含启用判定）迁至 render_peak_est_probe。
        render_peak_est_probe(priv, two_plane);

        const int dq = video_pass_query_begin(priv);   // GPU 计时起点
    // 两遍可分离 scaler：先把水平方向重采样到中间层（目标宽 × 源高），
    // 主 pass 只做垂直 6 taps。仅放大、且输出高度在 MNP_SCALE_MAXH 内时启用（opt-in）。
    // 中间层宽度 = **视频显示宽度**（不是整个 drawable）：否则主 pass 按 uv.x 采样时
    // 落在两个中间层 texel 之间，会多一次分数列插值（实测色度边缘能量 -5%）。
    int h_w_px = target_w;
    if (priv->view_mode == 0) {
        const float va = (priv->height > 0) ? (float)priv->width / (float)priv->height : 1.0f;
        const float wa = (target_h > 0) ? (float)target_w / (float)target_h : 1.0f;
        if (wa > va) h_w_px = (int)((float)target_h * va + 0.5f);
    }
    if (h_w_px < 16) h_w_px = 16;
    if (draw_video && priv->scale_2pass_enabled && scale_x >= 1.0f && scale_y >= 1.0f &&
        (priv->scale_max_h <= 0 || drawable_h <= priv->scale_max_h) &&
        gl_ensure_hscale(priv, h_w_px, priv->height)) {
        GLint prev_fb = 0, prev_vp[4] = {0, 0, 0, 0};
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fb);
        glGetIntegerv(GL_VIEWPORT, prev_vp);
        glBindFramebuffer(GL_FRAMEBUFFER, priv->h_fbo_);
        glViewport(0, 0, priv->h_w_, priv->h_h_);
        glUseProgram(priv->hscale_prog_);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, plane_y);
        glUniform1i(priv->h_uniform_tex_, 0);
        glUniform1i(priv->h_uniform_tex_u_, 1);
        glUniform1i(priv->h_uniform_tex_v_, 2);
        glUniform1i(priv->h_uniform_tex_uv_, 1);
        glUniform1i(priv->h_uniform_two_plane_, two_plane ? 1 : 0);
        glUniform1f(priv->h_uniform_bit_scale_, two_plane ? 1.0f : (ten_bit ? 64.0f : 1.0f));
        glUniform2f(priv->h_uniform_video_size_, (float)(priv->width > 0 ? priv->width : 1),
                    (float)(priv->height > 0 ? priv->height : 1));
        glBindVertexArray(priv->hscale_vao_);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev_fb);
        glViewport(prev_vp[0], prev_vp[1], prev_vp[2], prev_vp[3]);
        glBindVertexArray(priv->vao);
        glUseProgram(two_plane ? priv->shader_program_nv12 : priv->shader_program);
        {
            GLint u2 = two_plane ? priv->uniform_scale_2pass_nv12 : priv->uniform_scale_2pass;
            GLint ut = two_plane ? priv->uniform_tex_hy_nv12 : priv->uniform_tex_hy;
            glActiveTexture(GL_TEXTURE3);
            glBindTexture(GL_TEXTURE_2D, priv->h_tex_);
            glUniform1i(ut, 3);
            glUniform1i(u2, 1);
        }
    }

        glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
        if (burn > 1) {
            GLint prev_fb = 0;
            glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prev_fb);
            if (gl_ensure_burn_fb(priv, target_w, target_h)) {
                glBindFramebuffer(GL_FRAMEBUFFER, priv->burn_fb_);
                glViewport(0, 0, priv->burn_w_, priv->burn_h_);
                for (int i = 1; i < burn; i++) glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
                glViewport(0, 0, target_w, target_h);
                glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)prev_fb);
            }
        }
        if (dq) video_pass_query_end(priv);            // 只有关了才 End
        video_pass_query_collect(priv);                // 每帧都试回收（与 dq 无关）
    }

#ifdef _WIN32
    // interop 帧绘制完成 → 解锁 keyed mutex（释放给下一帧 D3D 写入）
    if (priv->frame_is_interop) {
        gl_interop_after_render(priv);
    }
#endif

    // 降分辨率 blit：FBO → 默认帧缓冲（段迁至 render_blit_scaled，注释随段走）。
    if (target_fb) {
        render_blit_scaled(priv, drawable_w, drawable_h);
    }

    glBindVertexArray(0);
    glUseProgram(0);

    // 【启动分段计时】首帧 gl_render 主体（含字幕/OSD/进度条合成，不含 swap）
    static int render_done_ticked = 0;
    if (!render_done_ticked) {
        render_done_ticked = 1;
        mnp_startup_c_tick("gl_first_render_done");
    }
    // 上下文丢失/错误检查与测试钩子迁至 render_check_gl_fault。
    if (render_check_gl_fault(priv, render_count) != 0) return -1;
    return draw_video ? 0 : -1;
}
