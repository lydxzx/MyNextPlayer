#ifndef MNP_VAAPI_EGL_H
#define MNP_VAAPI_EGL_H

/*
 * VAAPI → EGLImage 零拷贝导入（仅 Linux）。
 *
 * 用途：把 VAAPI 硬解帧的 DRM_PRIME 平面直接挂成 GL 纹理，省掉每帧
 * av_hwframe_transfer_data 的同步回读。调用前必须保证 GL 上下文在**当前线程**
 * 且已 current。
 *
 * 任何一步失败都返回非 0，调用方应保持原有的 DtoH 回退路径（不得直接不可播）。
 */

#ifdef __cplusplus
extern "C" {
#endif

typedef struct VaapiEgl VaapiEgl;

/* 探测并建立 EGL dma-buf 导入能力。返回 NULL = 不支持（原因已写入日志）。 */
VaapiEgl* mnp_vaapi_egl_create(void);
void mnp_vaapi_egl_destroy(VaapiEgl* v);

/* 能力描述（EGL vendor / 是否支持 modifier），用于启动日志。 */
const char* mnp_vaapi_egl_info(const VaapiEgl* v);

/*
 * 把一帧 AV_PIX_FMT_VAAPI 导入到已存在的两张 GL 纹理（Y / UV）。
 * av_frame 是 AVFrame*（擦成 void*，C 头不拉 avcodec 定义）。
 * 返回 0=成功；
 *     -1=interop 失败（导出/EGL/GL 任一环失败，err 里是确定原因）；
 *     MNP_VAAPI_EGL_FRAME_BAD=该表面自身解码失败（帧级错误，interop 基础设施
 *     正常）：调用方只能丢弃本帧，**不得**据此判定 interop 破裂。
 */
#define MNP_VAAPI_EGL_FRAME_BAD (-2)

int mnp_vaapi_egl_bind(VaapiEgl* v, void* av_frame, unsigned tex_y, unsigned tex_uv,
                       int width, int height, int is_p010, char* err, int err_len);

#ifdef __cplusplus
}
#endif

#endif /* MNP_VAAPI_EGL_H */
