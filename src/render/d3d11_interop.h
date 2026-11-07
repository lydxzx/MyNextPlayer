#ifndef MNP_D3D11_INTEROP_H
#define MNP_D3D11_INTEROP_H

// =====================================================================
// 【蓝图 P 项 / P2.1 Windows】D3D11VA→GL 零拷贝：D3D11 侧半边
//
// D3D11VA 解码输出是 array 纹理（planar P010/NV12），两条硬约束夹死了
// "注册整张 planar 纹理" 的做法：
//   ① WGL_NV_DX_interop 不支持 planar 格式——注册 P010 只会映射出
//      **亮度面**（实测 mapped=3840x2176、RGBA_bits=16/0/0/0，即单通道 R16），
//      色度面根本不在纹理里 → 采样 U=V=0 → 画面纯绿；
//   ② CopySubresourceRegion 不能从 planar 拷到非 planar（格式不兼容）。
// 故零拷贝路径改为：
//   ① 本模块：解码器纹理只带 BIND_DECODER（实测 BindFlags=0x200，无
//      SHADER_RESOURCE → 直接建 SRV 返回 E_INVALIDARG），故先 GPU 内
//      CopySubresourceRegion 到本方自建的 standalone 同格式纹理（带
//      SHADER_RESOURCE），再在其上建 **planar SRV**（plane0 = R16/R8_UNORM，
//      plane1 = R16G16/R8G8_UNORM），一个全屏像素 shader 分两 pass 写入两张
//      **非 planar 可共享** RT 纹理（Y: R16/R8 全分辨率；UV: R16G16/R8G8
//      半分辨率）——全程 GPU 内，不经 CPU（中转拷贝 4K P010 ~12MB 约 0.1ms）；
//      输出尺寸取视频尺寸（非 surface 对齐尺寸），顺带裁掉对齐填充；
//   ② gl_renderer.c（WGL_NV_DX_interop2 半边）：把两张纹理分别注册为
//      GL_R16/GL_RG16（或 R8/RG8）纹理，直接复用既有双平面 P010/NV12 程序。
//
// 仅 Windows 编译（C ABI，gl_renderer.c 直接调用）。
// =====================================================================

#ifdef __cplusplus
extern "C" {
#endif

typedef struct MnpD3D11Interop MnpD3D11Interop;

// 把解码器 array 纹理的某个 slice 拆分为 Y / UV 两张非 planar 可共享纹理。
// video_w/video_h = 视频尺寸（决定输出纹理尺寸，须为偶数）。
// 成功返回非 NULL（借用引用，实例持有；free 时释放）；失败返回 NULL
// → 调用方降级 SYNC-CPU。*inst 首次调用分配；内部按 device/尺寸/格式
// 变化自动重建。out_is_p010 非空时写回 1=P010（10-bit）/ 0=NV12（8-bit）。
void* mnp_d3d11_split_planes(MnpD3D11Interop** inst, void* d3d11_texture,
                             int slice_index, int video_w, int video_h,
                             int* out_is_p010);

// 拆分产物 Y / UV 纹理的 IDXGIResource*（wglDXRegisterObjectNV 的 hObject
// 规范类型；裸 ID3D11Texture2D* 注册实测失败）。实例缓存，free 释放。
// 未成功拆分时返回 NULL。
void* mnp_d3d11_get_dxgi_y(MnpD3D11Interop* inst);
void* mnp_d3d11_get_dxgi_uv(MnpD3D11Interop* inst);

// 实例持有的 ID3D11Device*（供 wglDXOpenDeviceNV；实例 free 时释放）。
void* mnp_d3d11_get_device(MnpD3D11Interop* inst);

// 释放实例与全部 D3D 资源。
void mnp_d3d11_interop_free(MnpD3D11Interop* inst);

#ifdef __cplusplus
}
#endif

#endif // MNP_D3D11_INTEROP_H
