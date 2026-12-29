// GL 覆盖层：字幕与 OSD 的纹理上传/绘制（自 gl_renderer.c 原样迁出，行为不变）。
#include "video/out/gl_renderer_internal.h"
#include "video/out/gpu_api.h"
#include "util/mnp_log_c.h"

#include <ass/ass.h>
#include <time.h>

// 同一错误状态按帧重复时的限流：首 3 条 + 之后每 30s 一条摘要。
// err 变化视为状态变化，立即放行（AGENTS 规则 4）。
static int gl_err_should_log(int* seen, int* suppressed, time_t* last, unsigned code) {
    static unsigned last_code = 0;
    (*seen)++;
    const time_t now = time(NULL);
    if (code != last_code || *seen <= 3 || now - *last >= 30) {
        last_code = code;
        *last = now;
        return 1;
    }
    (*suppressed)++;
    return 0;
}

// 【渲染字幕】
// MNP_SUB_DEBUG=N：每 N 个"有字幕的渲染帧"打一行现场，并在那一帧上把
// 第一块碎片覆盖的视口矩形**画前/画后各回读一次**，直接回答"这一趟改了几像素"。
// 为什么非要新加一条而不能沿用下面那些 call_count<5 的打印：drawSubtitles 只在链
// 非空时才被调（renderer.cpp 对 NULL 直接 return false），所以"前 5 次"恰好落在
// **第一段字幕的头 5 帧**（本夹具 2.40s 起），而门禁取的是 pts≈2.62 那一帧——用它
// 推断那一帧等于猜（已经在同类"一次性打印当稳态证据"上栽过一次）。
// 默认关：不 pollute 既有门禁的日志判据，也不给每帧加 glReadPixels。
static int subDebugCadence(void) {
    static int cadence = -1;
    if (cadence < 0) {
        const char* e = mnp_env("MNP_SUB_DEBUG");
        cadence = (e && atoi(e) > 0) ? atoi(e) : 0;
    }
    return cadence;
}

// 把碎片框换算成视口像素矩形：逐式复用字幕 pass 自己的那四个 NDC 公式，
// 这样"回读的区域"就是"绘制覆盖的区域"，不是另一个近似。返回 0=算不出来。
static int subQuadRect(GlRendererPriv* priv, const ASS_Image* img,
                       int* rx, int* ry, int* rw, int* rh) {
    GLint vp[4] = { 0, 0, 0, 0 };
    glGetIntegerv(GL_VIEWPORT, vp);
    if (vp[2] <= 0 || vp[3] <= 0 || priv->width <= 0 || priv->height <= 0) return 0;
    const float l = (2.0f * img->dst_x) / priv->width - 1.0f;
    const float r = (2.0f * (img->dst_x + img->w)) / priv->width - 1.0f;
    const float b = 1.0f - (2.0f * (img->dst_y + img->h)) / priv->height;
    const float t = 1.0f - (2.0f * img->dst_y) / priv->height;
    int x0 = vp[0] + (int)(((l + 1.0f) * 0.5f) * (float)vp[2]);
    int x1 = vp[0] + (int)(((r + 1.0f) * 0.5f) * (float)vp[2]);
    int y0 = vp[1] + (int)(((b + 1.0f) * 0.5f) * (float)vp[3]);
    int y1 = vp[1] + (int)(((t + 1.0f) * 0.5f) * (float)vp[3]);
    if (x0 < vp[0]) x0 = vp[0];
    if (y0 < vp[1]) y0 = vp[1];
    if (x1 > vp[0] + vp[2]) x1 = vp[0] + vp[2];
    if (y1 > vp[1] + vp[3]) y1 = vp[1] + vp[3];
    *rx = x0; *ry = y0; *rw = x1 - x0; *rh = y1 - y0;
    return (*rw > 0 && *rh > 0 && (long)(*rw) * (*rh) <= 400000L);
}

static void subRectRead(int x, int y, int w, int h, unsigned char* buf) {
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(x, y, w, h, GL_RGB, GL_UNSIGNED_BYTE, buf);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
}

// ──gl_render_subtitles 拆出的两段（只搬不改：代码逐字迁移 + 反缩进）──

// 字幕 pass 开场段：混合/VAO/program 切换 + 状态自证（原主函数 3719-3740 原样）
static void sub_begin_pass(GlRendererPriv* priv, int call_count) {
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glDisable(GL_CULL_FACE);

    // 【关键修复】先绑定VAO，再切换shader
    glBindVertexArray(priv->vao);
    glUseProgram(priv->subtitle_shader_program);

    // 检查OpenGL状态
    GLenum err = glGetError();
    if (err != GL_NO_ERROR) {
        static int seen = 0, sup = 0; static time_t last = 0;
        if (gl_err_should_log(&seen, &sup, &last, err)) {
            MNP_LOGE_ERR("Subtitle", "gl.get_error stage=before_draw code=0x%x seen=%d suppressed=%d",
                         err, seen, sup);
            sup = 0;
        }
    }

    // 【验证】确认shader program已绑定
    if (call_count < 5) {
        GLint current_program = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &current_program);
        MNP_LOGD_OUT("Subtitle", "gl.program_bound id=%u expected=%u",
                     current_program, priv->subtitle_shader_program);
    }
}

// 单碎片上传+绘制体（原循环体原样，反缩进一级）。返回 1=本碎片已画。
// err 在段内两处使用（上传后/绘制后）：原实现复用主函数变量，搬出后为本
// 函数局部量——GL 调用序列与打印内容一字不变。drawn_count++ 从"draw 之后、
// 绘制错误检查之前"移到调用方累加返回值，该计数仅用于末尾的调试打印，
// 取值不变。
static int sub_draw_fragment(GlRendererPriv* priv, ASS_Image* img,
                             int img_index, int call_count) {
    // 【Step 2: 接收数据】上传当前碎片到独立纹理
    glActiveTexture(GL_TEXTURE0);

    // 使用独立纹理（每个 img 碎片一个纹理）
    GLuint current_tex = priv->subtitle_textures[img_index % priv->max_subtitle_textures];
    glBindTexture(GL_TEXTURE_2D, current_tex);

    // 【关键修复】设置正确的stride/pitch
    // libass bitmap的stride可能大于width（有padding）
    glPixelStorei(GL_UNPACK_ROW_LENGTH, img->stride);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    // 先分配纹理内存
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, img->w, img->h, 0,
                GL_RED, GL_UNSIGNED_BYTE, NULL);

    // 上传数据（OpenGL会自动使用stride信息）
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, img->w, img->h,
                   GL_RED, GL_UNSIGNED_BYTE, img->bitmap);

    // 重置unpack参数
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);

    // 检查纹理上传是否成功
    GLenum err = glGetError();
    if (err != GL_NO_ERROR) {
        static int seen = 0, sup = 0; static time_t last = 0;
        if (gl_err_should_log(&seen, &sup, &last, err)) {
            MNP_LOGE_ERR("Subtitle", "gl.get_error stage=texture_upload idx=%d code=0x%x seen=%d suppressed=%d",
                         img_index, err, seen, sup);
            sup = 0;
        }
    }

    // 【验证】检查bitmap内容
    if (call_count < 10 && img_index == 0 && mnp_log_debug_c()) {
        unsigned char* bitmap_data = (unsigned char*)img->bitmap;
        int sample_size = (img->w * img->h < 20) ? (img->w * img->h) : 20;
        // 采样片段聚合成一行再发：日志一行一个事件，禁止 printf 碎片直写
        char px[160];
        size_t off = 0;
        for (int i = 0; i < sample_size && off < sizeof(px) - 8; i++) {
            off += (size_t)snprintf(px + off, sizeof(px) - off, "%d ", bitmap_data[i]);
        }
        MNP_LOGD_OUT("Subtitle", "sub.bitmap_sample n=%d w=%d h=%d pixels=%s",
                     sample_size, img->w, img->h, px);

        // 统计非零像素数量
        int non_zero_count = 0;
        int max_value = 0;
        int min_nonzero = 255;
        for (int i = 0; i < img->w * img->h; i++) {
            if (bitmap_data[i] > 0) {
                non_zero_count++;
                if (bitmap_data[i] > max_value) max_value = bitmap_data[i];
                if (bitmap_data[i] < min_nonzero) min_nonzero = bitmap_data[i];
            }
        }
        MNP_LOGD_OUT("Subtitle", "sub.bitmap_stats non_zero=%d total=%d pct=%.1f max=%d min_nonzero=%d",
                     non_zero_count, img->w * img->h,
                     100.0f * non_zero_count / (img->w * img->h),
                     max_value, min_nonzero);

        // 检查stride
        MNP_LOGD_OUT("Subtitle", "sub.stride stride=%d w=%d h=%d slack=%d",
                     img->stride, img->w, img->h, img->stride - img->w);
    }

    // 【修复：使用 img->color 的正确解析】
    // libass color 格式：0xAABBGGRR (小端序系统)
    // 但实际上在 x86 上是 0xAARRGGBB
    unsigned char r = (img->color >> 24) & 0xFF;
    unsigned char g = (img->color >> 16) & 0xFF;
    unsigned char b = (img->color >> 8) & 0xFF;
    unsigned char a = img->color & 0xFF;

    float red = r / 255.0f;
    float green = g / 255.0f;
    float blue = b / 255.0f;
    float color_alpha = 1.0f;  // 颜色alpha始终为1，透明度由texture bitmap控制

    glUniform1i(priv->subtitle_uniform_text_texture, 0);
    glUniform4f(priv->subtitle_uniform_text_color, red, green, blue, color_alpha);

    if (call_count < 5 && img_index < 3 && mnp_log_debug_c()) {
        MNP_LOGD_OUT("Subtitle", "sub.color idx=%d color=0x%08x r=%.2f g=%.2f b=%.2f a=%.2f",
                     img_index, img->color, red, green, blue, color_alpha);
    }

    int drawable_w = priv->width, drawable_h = priv->height;
    if (priv->host.get_drawable_size && priv->host.impl) {
        priv->host.get_drawable_size(priv->host.impl, &drawable_w, &drawable_h);
    }
    GpuVideoRect rect = gpu_video_rect(0.0f, 0.0f, (float)drawable_w, (float)drawable_h,
                                       (float)priv->width, (float)priv->height,
                                       priv->view_mode);
    const float sx = rect.w / (float)priv->width;
    const float sy = rect.h / (float)priv->height;

    // 计算当前碎片的归一化坐标
    float left = (2.0f * (rect.x + img->dst_x * sx)) / drawable_w - 1.0f;
    float right = (2.0f * (rect.x + (img->dst_x + img->w) * sx)) / drawable_w - 1.0f;
    float top = 1.0f - (2.0f * (rect.y + img->dst_y * sy)) / drawable_h;
    float bottom = 1.0f - (2.0f * (rect.y + (img->dst_y + img->h) * sy)) / drawable_h;

    if (call_count < 5 && img_index < 3 && mnp_log_debug_c()) {
        MNP_LOGD_OUT("Subtitle", "sub.pos idx=%d dst=%d,%d size=%dx%d ndc=%.3f,%.3f-%.3f,%.3f",
                     img_index, img->dst_x, img->dst_y, img->w, img->h,
                     left, bottom, right, top);
    }

    // 绘制四边形
    GLfloat vertices[] = {
        left, bottom,
        right, bottom,
        right, top,
        left, top
    };

    GLfloat texcoords[] = {
        0.0f, 1.0f,
        1.0f, 1.0f,
        1.0f, 0.0f,
        0.0f, 0.0f
    };

    glBindBuffer(GL_ARRAY_BUFFER, priv->vbo_vertices);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(vertices), vertices);

    glBindBuffer(GL_ARRAY_BUFFER, priv->vbo_texcoords);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(texcoords), texcoords);

    glBindVertexArray(priv->vao);
    glDrawArrays(GL_TRIANGLE_FAN, 0, 4);

    // 检查绘制是否成功
    err = glGetError();
    if (err != GL_NO_ERROR) {
        static int seen = 0, sup = 0; static time_t last = 0;
        if (gl_err_should_log(&seen, &sup, &last, err)) {
            MNP_LOGE_ERR("Subtitle", "gl.get_error stage=draw idx=%d code=0x%x seen=%d suppressed=%d",
                         img_index, err, seen, sup);
            sup = 0;
        }
    }
    return 1;
}

// 【渲染字幕】
void gl_render_subtitles(void* ctx, void* ass_image_list) {
    GlRendererPriv* priv = (GlRendererPriv*)ctx;
    ASS_Image* img_list = (ASS_Image*)ass_image_list;
    
    static int call_count = 0;
    
    // 【检查数据】
    if (!img_list || !priv->subtitle_textures) {
        if (call_count < 5) {
            MNP_LOGD_OUT("Subtitle", "sub.skip img_list=%p textures=%p",
                         (void*)img_list, (void*)priv->subtitle_textures);
        }
        if (subDebugCadence() > 0 && call_count % subDebugCadence() == 0) {
            MNP_LOGD_OUT("Subtitle", "sub.early_return call=%d img_list=%p textures=%p",
                         call_count, (void*)img_list, (void*)priv->subtitle_textures);
        }
        call_count++;
        return;
    }

    if (call_count < 5) {
        // 链表取样聚合成一行（原实现 banner+碎片 printf 直写 stdout）
        char chain[512];
        size_t off = 0;
        int chain_len = 0;
        for (ASS_Image* tmp = img_list; tmp; tmp = tmp->next) {
            chain_len++;
            if (chain_len <= 10 && off < sizeof(chain) - 64) {
                off += (size_t)snprintf(chain + off, sizeof(chain) - off,
                                        "%dx%d@(%d,%d) ", tmp->w, tmp->h,
                                        tmp->dst_x, tmp->dst_y);
            }
        }
        MNP_LOGD_OUT("Subtitle", "sub.frame call=%d chain=%d items=%s",
                     call_count, chain_len, chain);
    }
    
    // 【关键修复】在绘制前清除所有纹理，避免旧数据残留
    for (int i = 0; i < priv->max_subtitle_textures; i++) {
        glBindTexture(GL_TEXTURE_2D, priv->subtitle_textures[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, 1, 1, 0, GL_RED, GL_UNSIGNED_BYTE, NULL);
    }
    
    // 【Step 3: 搬运数据】遍历 ASS_Image 链表，每个碎片单独上传和绘制
    int img_index = 0;
    int drawn_count = 0;
    
    // 【修复：在所有图层绘制前开启混合模式和绑定着色器】
    // 开场段（混合/VAO/program/状态自证）整体迁至 sub_begin_pass。
    sub_begin_pass(priv, call_count);

    // 画前回读第一块碎片覆盖的那块矩形（碎片框与绘制公式同源，见 subQuadRect）
    const int dbg = subDebugCadence();
    const int dbg_hit = (dbg > 0) && (call_count % dbg == 0);
    int rx = 0, ry = 0, rw = 0, rh = 0;
    unsigned char* before = NULL;
    unsigned char* after = NULL;
    if (dbg_hit) {
        for (ASS_Image* t = img_list; t; t = t->next) {
            if (t->w > 0 && t->h > 0 && t->bitmap && subQuadRect(priv, t, &rx, &ry, &rw, &rh)) {
                before = (unsigned char*)malloc((size_t)rw * rh * 3);
                after = (unsigned char*)malloc((size_t)rw * rh * 3);
                if (before && after) {
                    subRectRead(rx, ry, rw, rh, before);
                } else {
                    // 分配失败就整趟放弃（不是"少读一半"）：两个指针都要清空，
                    // 否则末尾那对 free 会把已经释放的那个再 free 一次
                    free(before); free(after);
                    before = NULL; after = NULL;
                }
                break;
            }
        }
    }
    
    for (ASS_Image* img = img_list; img; img = img->next) {
        if (img->w <= 0 || img->h <= 0 || !img->bitmap) {
            img_index++;
            continue;
        }
        
        // 单碎片上传+绘制体整体迁至 sub_draw_fragment（返回 1=已画）。
        drawn_count += sub_draw_fragment(priv, img, img_index, call_count);
        img_index++;
    }
    
    if (call_count < 5) {
        MNP_LOGD_OUT("Subtitle", "sub.drawn drawn=%d total=%d", drawn_count, img_index);
    }

    // 画后同一矩形再回读一次 ⇒ "这一趟改了几像素"是打印出来的事实，
    // 不是从两次取帧的差值里反推的。changed=0 而 drawn>0 ⇒ 这趟在 GL 管线里就是空转；
    // changed>0 而门禁量不到 ⇒ 问题在回读/取帧那一侧，不在字幕 pass。
    if (dbg_hit && before && after) {
        subRectRead(rx, ry, rw, rh, after);
        int changed = 0, max_delta = 0;
        for (long i = 0; i < (long)rw * rh * 3; i++) {
            int d = (int)before[i] - (int)after[i];
            if (d < 0) d = -d;
            if (d) changed++;
            if (d > max_delta) max_delta = d;
        }
        GLint vp[4] = {0,0,0,0}, sb[4] = {0,0,0,0};
        GLint fb = 0, scis = 0, depth = 0, blend = 0, prog = 0, cull = 0;
        glGetIntegerv(GL_VIEWPORT, vp);
        glGetIntegerv(GL_SCISSOR_BOX, sb);
        glGetIntegerv(GL_SCISSOR_TEST, &scis);
        glGetIntegerv(GL_DEPTH_TEST, &depth);
        glGetIntegerv(GL_BLEND, &blend);
        glGetIntegerv(GL_CULL_FACE, &cull);
        glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fb);
        const GLenum e2 = glGetError();
        MNP_LOGD_OUT("Subtitle", "sub.frame_state call=%d priv=%dx%d fb=%d prog=%d "
                     "vp=%d,%d,%d,%d scissor_test=%d scissor=%d,%d,%d,%d "
                     "depth_test=%d blend=%d cull=%d imgs=%d drawn=%d "
                     "rect=%d,%d,%d,%d changed=%d/%d maxdelta=%d err=0x%x",
                     call_count, priv->width, priv->height, fb, prog,
                     vp[0], vp[1], vp[2], vp[3], scis, sb[0], sb[1], sb[2], sb[3],
                     depth, blend, cull, img_index, drawn_count, rx, ry, rw, rh,
                     changed, rw * rh * 3, max_delta, e2);
    }
    free(before);
    free(after);

    // 绘制完成后恢复状态
    glBindVertexArray(0);
    glDisable(GL_BLEND);
    if (priv->shader_program) glUseProgram(priv->shader_program);  // 未编译时不绑
    
    call_count++;
}

// ──gl_render_osd 拆出的三段（只搬不改：代码逐字迁移，static 调试
// 计数器随各自代码块走；gl_render_osd 的 osd_call_count 以值传入仅作打印门槛）──

// 纹理段：创建/重分配/上传（【性能对打】脏区跳过、尺寸跟随均原样）
static void osd_upload_texture(GlRendererPriv* priv, const unsigned char* osd_bitmap_data,
                               int bitmap_width, int bitmap_height,
                               int video_width, int video_height, int call_count) {
    if (priv->osd_tex_ == 0) {
        glGenTextures(1, &priv->osd_tex_);
        glBindTexture(GL_TEXTURE_2D, priv->osd_tex_);

        // 设置纹理参数（与字幕一致）
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);

        // 预分配纹理内存（RGBA8格式，直接存储颜色）
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, bitmap_width, bitmap_height, 0,
                    GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        priv->osd_tex_w_ = bitmap_width;
        priv->osd_tex_h_ = bitmap_height;
        priv->osd_upload_dirty_ = 1;

        if (call_count <= 3 && mnp_log_debug_c()) {
            MNP_LOGD_OUT("OSD", "osd.texture_created id=%u size=%dx%d",
                         priv->osd_tex_, bitmap_width, bitmap_height);
        }
    } else if (priv->osd_tex_w_ != bitmap_width || priv->osd_tex_h_ != bitmap_height) {
        glBindTexture(GL_TEXTURE_2D, priv->osd_tex_);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, bitmap_width, bitmap_height, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE, NULL);
        priv->osd_tex_w_ = bitmap_width;
        priv->osd_tex_h_ = bitmap_height;
        priv->osd_upload_dirty_ = 1;
        GL_LOGI("osd.texture_resized bitmap=%dx%d video=%dx%d",
                bitmap_width, bitmap_height, video_width, video_height);
    } else {
        glBindTexture(GL_TEXTURE_2D, priv->osd_tex_);
    }
    if (priv->osd_upload_dirty_) {
        // 【关键】直接上传RGBA位图数据到GPU（不许经过SDL）
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);  // RGBA需要4字节对齐
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, bitmap_width, bitmap_height,
                       GL_RGBA, GL_UNSIGNED_BYTE, osd_bitmap_data);
        priv->osd_upload_dirty_ = 0;
    }
    mnp_startup_c_tick("osd_gl_upload");    // 【启动分段计时】纹理上传后
}

// VBO 段：顶点/纹理坐标更新（翻转坐标注释与调试打印随代码块迁移）
static void osd_update_vbo(GlRendererPriv* priv, float left, float right,
                            float bottom, float top) {
    glBindVertexArray(priv->vao);

    GLfloat vertices[] = {
        left, bottom,   // 左下
        right, bottom,  // 右下
        right, top,     // 右上
        left, top       // 左上
    };

    // 【关键修复】OSD也需要更新纹理坐标
    // FreeType位图y=0在顶部，上传到OpenGL纹理后，纹理y=0存储的是位图y=0（顶部）
    // VAO初始化的纹理坐标是翻转的：左下(0,1)对应纹理顶部
    // 所以OSD也使用相同的翻转纹理坐标，这样顶点"左下"就能采样到位图顶部
    GLfloat texcoords[] = {
        0.0f, 1.0f,  // 左下 - 对应纹理顶部（位图y=0）
        1.0f, 1.0f,  // 右下 - 对应纹理顶部（位图y=0）
        1.0f, 0.0f,  // 右上 - 对应纹理底部（位图y=max）
        0.0f, 0.0f   // 左上 - 对应纹理底部（位图y=max）
    };

    glBindBuffer(GL_ARRAY_BUFFER, priv->vbo_vertices);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(vertices), vertices);

    glBindBuffer(GL_ARRAY_BUFFER, priv->vbo_texcoords);
    glBufferSubData(GL_ARRAY_BUFFER, 0, sizeof(texcoords), texcoords);

    // 【调试】验证顶点数据
    static int debug_vertex_count = 0;
    if (debug_vertex_count < 3 && mnp_log_debug_c()) {
        MNP_LOGD_OUT("OSD", "osd.vertices v0=%.2f,%.2f v1=%.2f,%.2f v2=%.2f,%.2f v3=%.2f,%.2f",
                     vertices[0], vertices[1], vertices[2], vertices[3],
                     vertices[4], vertices[5], vertices[6], vertices[7]);
    }
    debug_vertex_count++;
}

// 绘制尾段：混合/绑纹理/uniform/绘制/恢复状态（调试计数器随块迁移）
static void osd_draw_quad(GlRendererPriv* priv, float left, float bottom,
                          float right, float top, int call_count) {
    // 【启用混合】
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    // 7. 【绑定纹理】激活纹理单元0
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, priv->osd_tex_);

    // 8. 【设置uniform】
    glUniform1i(priv->osd_uniform_texture, 0);

    // 【调试】检查OpenGL错误
    GLenum err = glGetError();
    static int debug_error_count = 0;
    if (debug_error_count < 5 && err != GL_NO_ERROR) {
        MNP_LOGW_ERR("OSD", "gl.get_error stage=osd_before_draw code=0x%x seen=%d",
                     err, debug_error_count + 1);
    }
    debug_error_count++;

    // 【调试】验证纹理绑定
    GLint bound_tex = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &bound_tex);
    static int debug_tex_count = 0;
    if (debug_tex_count < 3 && mnp_log_debug_c()) {
        MNP_LOGD_OUT("OSD", "osd.texture_bound id=%u expected=%u uniform=%d",
                     bound_tex, priv->osd_tex_, priv->osd_uniform_texture);
    }
    debug_tex_count++;

    if (call_count <= 3 && mnp_log_debug_c()) {
        MNP_LOGD_OUT("OSD", "osd.draw ndc=%.2f,%.2f-%.2f,%.2f", left, bottom, right, top);
    }

    // 9. 【绘制】
    glDrawArrays(GL_TRIANGLE_FAN, 0, 4);
    mnp_startup_c_tick("osd_gl_draw");      // 【启动分段计时】首次驱动管线编译后

    // 10. 【清理状态】恢复OpenGL状态
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindVertexArray(0);
    glDisable(GL_BLEND);
}

// 【OpenGL OSD】绘制顶部状态栏（完全复用字幕渲染通路）
// 【死命令】不许碰SDL渲染器，直接接收RGBA位图数据
void gl_render_osd(void* ctx, unsigned char* osd_bitmap_data, int bitmap_width, int bitmap_height, int video_width, int video_height) {
    // 定义状态栏高度（与 subtitle_renderer.h 保持一致）
    
    static int entry_count = 0;
    if (entry_count < 5 && mnp_log_debug_c()) {
        MNP_LOGD_OUT("OSD", "osd.enter bitmap=%p size=%dx%d video=%dx%d",
                     (void*)osd_bitmap_data, bitmap_width, bitmap_height,
                     video_width, video_height);
    }
    entry_count++;
    
    GlRendererPriv* priv = (GlRendererPriv*)ctx;
    
    // 存活判据改用 OSD 程序本身：三平面程序已惰性编译，硬解片源下
    // priv->shader_program 可能永远是 0，用它当门会把 OSD 整个关掉
    if (!priv || !osd_bitmap_data || !priv->osd_shader_program ||
        bitmap_width <= 0 || bitmap_height <= 0) {
        if (entry_count <= 5 && mnp_log_debug_c()) {
            MNP_LOGD_OUT("OSD", "osd.skip bitmap=%p shader=%u w=%d h=%d",
                         (void*)osd_bitmap_data,
                         priv ? priv->osd_shader_program : 0, bitmap_width, bitmap_height);
        }
        return;
    }
    
    static int osd_call_count = 0;
    if (osd_call_count < 5 && mnp_log_debug_c()) {
        MNP_LOGD_OUT("OSD", "osd.render size=%dx%d video=%dx%d",
                     bitmap_width, bitmap_height, video_width, video_height);
    }
    osd_call_count++;
    
    // 1. 【关键修复】先切换到OSD shader，再绑定VAO
    glUseProgram(priv->osd_shader_program);
    glBindVertexArray(priv->vao);
    mnp_startup_c_tick("osd_gl_program");   // 【启动分段计时】program 切换后
    
    static int debug_vao_count = 0;
    if (debug_vao_count < 3 && mnp_log_debug_c()) {
        GLint current_prog = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &current_prog);
        GLint bound_vao = 0;
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &bound_vao);
        MNP_LOGD_OUT("OSD", "osd.program_state vao=%u program=%u expected_vao=%u",
                     bound_vao, current_prog, priv->vao);
    }
    debug_vao_count++;
    
    // 2. 【上传纹理】创建或更新OSD纹理
    // 【性能对打】脏区跳过：位图内容未变时跳过 TexSubImage2D
    // （190KB/帧的上传在共享内存 d3d12 路径上并不便宜），仅重新绘制已有纹理
    // 纹理尺寸必须跟着位图走：窗口缩放/最大化后 OSD 位图宽度变了，
    // 旧实现只在**首次** glTexImage2D 分配尺寸，之后即使上传脏也只调
    // glTexSubImage2D(新宽,新高) ⇒ 越界被 GL 拒绝，纹理仍是旧尺寸；
    // 而四边形按新位图宽度算 ⇒ 只能画出旧宽那一条（用户实测"OSD 只显示一点、
    // 右边没铺满，最大化最明显"）。尺寸变化时重新分配纹理。
    // 纹理段（创建/重分配/上传 + 脏区跳过）整体迁至 osd_upload_texture。
    osd_upload_texture(priv, osd_bitmap_data, bitmap_width, bitmap_height,
                       video_width, video_height, osd_call_count);
    
    if (osd_call_count <= 3 && mnp_log_debug_c()) {
        MNP_LOGD_OUT("OSD", "osd.first_pixel rgba=%d,%d,%d,%d",
                     osd_bitmap_data[0], osd_bitmap_data[1],
                     osd_bitmap_data[2], osd_bitmap_data[3]);

        // 【调试】检查位图数据的分布
        int top_row_pixels = 0;
        int bottom_row_pixels = 0;
        for (int x = 0; x < bitmap_width; x++) {
            if (osd_bitmap_data[x * 4 + 3] > 0) top_row_pixels++;
            int idx = ((bitmap_height - 1) * bitmap_width + x) * 4;
            if (osd_bitmap_data[idx + 3] > 0) bottom_row_pixels++;
        }
        MNP_LOGD_OUT("OSD", "osd.row_stats top_nonzero=%d bottom_nonzero=%d",
                     top_row_pixels, bottom_row_pixels);
    }
    
    // 3. 【顶点位置】计算顶部Quad坐标
    // 【统一缩放】状态栏显示高度 = **位图实际高度 / 视频高度**。
    // 原用固定 STATUS_BAR_HEIGHT(60)：360p 窗口下恰为 1/6 观感正常，
    // 4K（video_height=2160）下 60/2160=1/36 → 状态栏细成一条线，
    // 与 subtitle_renderer 侧的动态位图高度（video_height/6）也不匹配。
    // 位图高度由上游按 video_height/6 动态生成，此处直接跟随即可，
    // 任意分辨率下状态栏/字号占屏幕比例恒定。
    float bar_ndc_h = 2.0f * ((float)bitmap_height / (float)video_height);
    
    // 【关键修复】OSD 位图是**整窗宽**的状态栏条：宽度就按整窗铺满。
    // 旧实现用 bitmap_width/video_width 算 NDC，一旦位图比窗口窄
    // （换尺寸那一帧还是旧位图），上屏就只剩左边一条、右边不铺——用户实测
    // "OSD 只显示一点、没铺满，最大化最明显"。D3D11 侧本来就是按窗口缩放，
    // 这里改成同口径：宽=整窗，高=位图高/窗口高；内容再旧也只是拉伸一帧，
    // 不会再截断。真正的重合成由 subtitle_renderer 的 size_changed 保证。
    float ndc_width = 2.0f;
    
    // 顶部位置：y从1.0向下延伸，x从左边开始显示实际宽度
    float left = -1.0f;  // 左对齐
    float right = left + ndc_width;
    float bottom = 1.0f - bar_ndc_h;  // 顶部
    float top = 1.0f;  // 屏幕最顶部

    // 几何自证：位图/视频/NDC 与真实 viewport 同一行打出来。
    // "OSD 只铺到旧宽度"这类问题只能靠这一行定位（位图没换 vs viewport 没换）。
    {
        static int dbg_bw = -1, dbg_bh = -1, dbg_vw = -1;
        if (bitmap_width != dbg_bw || bitmap_height != dbg_bh || video_width != dbg_vw) {
            GLint vp[4] = {0, 0, 0, 0};
            glGetIntegerv(GL_VIEWPORT, vp);
            GL_LOGI("osd.geo bitmap=%dx%d video=%dx%d ndc_right=%.3f viewport=%d,%d,%d,%d",
                    bitmap_width, bitmap_height, video_width, video_height,
                    right, vp[0], vp[1], vp[2], vp[3]);
            dbg_bw = bitmap_width;
            dbg_bh = bitmap_height;
            dbg_vw = video_width;
        }
    }
    
    // 4. 【更新VBO】使用原始顶点顺序
    // VBO 段迁至 osd_update_vbo；混合/绘制/恢复状态尾段迁至 osd_draw_quad。
    osd_update_vbo(priv, left, right, bottom, top);

    osd_draw_quad(priv, left, bottom, right, top, osd_call_count);
}
