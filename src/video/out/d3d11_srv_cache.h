#ifndef MNP_VIDEO_OUT_D3D11_SRV_CACHE_H
#define MNP_VIDEO_OUT_D3D11_SRV_CACHE_H
// 直采（解码纹理）SRV 缓存命中判定 —— 从 d3d11_video_pass.cpp 的 bind_frame 抽出的纯函数，
// 抽出来的唯一理由是它能被单测钉死（tests/test_d3d11_srv_cache.cpp，logic 秒级）。
//
// 为什么判据里必须有 direct_view：draw_current 用它选这一帧要采样的 SRV
// （true → srv_y/srv_c 解码纹理；false → cpu_srv_y/cpu_srv_c 自建纹理）。
// CPU 帧路径（软解帧 / 直采不可用时的降级帧）会把 direct_view 置 false，但它**不动**
// tex_key / slice_key / srv_y / srv_c（那三个描述的是"上一次直采绑的是哪张解码纹理"）。
// 于是"上传过一张 CPU 帧之后又回到同一张解码纹理"（解码池是小环，同一个纹理对象很快
// 会再出现）时，只比 (tex, slice, 有 SRV) 就会命中并 return 0：
//   · direct_view 留在 false ⇒ 这一帧拿 cpu_srv_y 去画，画的是上一张软解帧；
//   · cpu_srv_y/cpu_srv_c 为空时 draw_current 直接返回 -1 ⇒ 一帧正常解码的 HW 帧
//     被静默丢弃（对外表现为"偶发掉一帧"，离现场很远）。
// 这与 path_tag 那条同族：少考虑一档状态，症状出现在离判据很远的地方。

namespace jishi { namespace gfx {

// tex/tex_key 都是 ID3D11Texture2D*，调用方转 void* 传进来（本头不引 d3d11.h，
// 保持纯逻辑可单测）。slice 是 Texture2DArray 的切片号。
inline bool d3d11SrvCacheHit(bool direct_view, const void* tex_key, const void* tex,
                             int slice_key, int slice,
                             bool have_srv_y, bool have_srv_c) {
    return direct_view && have_srv_y && have_srv_c &&
           tex == tex_key && slice == slice_key;
}

}}  // namespace jishi::gfx

#endif  // MNP_VIDEO_OUT_D3D11_SRV_CACHE_H