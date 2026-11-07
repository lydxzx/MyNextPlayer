#ifndef RENDER_BACKEND_H
#define RENDER_BACKEND_H
// =====================================================================
// 【第9章 R 项 / P3】"到底哪个后端在合成"收成一处
//
// 这句判断原来被抄了四份，而且每份的字符串集合不一样：
//   · renderer.cpp init（认 gl / d3d11 / direct3d11）
//   · renderer.cpp gpuPathActive（认 gl / d3d11 / direct3d11）
//   · async_pipeline.cpp 取帧档（曾经只认 gl ⇒ d3d11 掉进 SDL 呈现分支，一帧不呈现）
//   · subtitle_renderer.cpp renderOsdToTexture（只认 gl ⇒ d3d11 下**顶栏整层不合成**，
//     OSD 位图尺寸被置 0，管线拿不到东西可画，症状是"没有 OSD"而不是报错）
// 抄一份就多一份会漂移的表。这里把三种**不同的问法**分开命名，别再混用：
//   renderBackendIsGl()     请求的是 GL 分层合成
//   renderBackendIsD3D11()  请求的是 D3D11（同 API 直采那条）
//   gpuComposeActive()      上面两者之一 = GPU 分层合成在用（替代原来那句 "gl"）
//
// 唯一数据源仍是环境变量 RENDER_BACKEND（main.cpp 把 --backend / 配置里的
// render_backend 写进来），所以这些函数在 Renderer 建好之前也能问——这正是
// 解码器 init 与 renderer init 并发（#48-A）时唯一安全的问法。
// =====================================================================
#include <cstdlib>
#include <cstring>

namespace jishi { namespace render {

inline const char* renderBackendEnv() { return std::getenv("RENDER_BACKEND"); }

inline bool renderBackendIsGl() {
    const char* b = renderBackendEnv();
    return b && std::strcmp(b, "gl") == 0;
}

inline bool renderBackendIsD3D11() {
    const char* b = renderBackendEnv();
    return b && (std::strcmp(b, "d3d11") == 0 || std::strcmp(b, "direct3d11") == 0);
}

// 【VK-R1】Vulkan 呈现后端：必须显式选（--backend vk / 配置 backend=vk），
// GL/D3D11 的默认路径与判据一字不变。
inline bool renderBackendIsVk() {
    const char* b = renderBackendEnv();
    return b && (std::strcmp(b, "vk") == 0 || std::strcmp(b, "vulkan") == 0);
}

inline bool gpuComposeActive() {
    return renderBackendIsGl() || renderBackendIsD3D11() || renderBackendIsVk();
}

// 【复检·白名单】用户可选的呈现后端名。RENDER_BACKEND 的合法值：
//   gl    —— GL 分层合成（Linux 默认 / Windows 显式选项与回退）
//   d3d11 —— D3D11 同 API 直采（Windows 默认）
//   sw    —— 软件呈现（GL 不可用时的回退）
//   vk    —— Vulkan 呈现（【VK-R1】MVP 接入中；必须显式选，不参与默认/自动）
inline bool renderBackendNameValid(const char* name) {
    if (!name) return false;
    return std::strcmp(name, "gl") == 0 || std::strcmp(name, "d3d11") == 0 ||
           std::strcmp(name, "direct3d11") == 0 || std::strcmp(name, "sw") == 0 ||
           std::strcmp(name, "vk") == 0 || std::strcmp(name, "vulkan") == 0;
}

// 白名单的规范名（日志/OSD 用同一拼法，避免 "direct3d11" 这种历史别名外泄）
inline const char* renderBackendCanonical(const char* name) {
    if (!name) return "sw";
    if (std::strcmp(name, "gl") == 0) return "gl";
    if (std::strcmp(name, "d3d11") == 0 || std::strcmp(name, "direct3d11") == 0) {
        return "d3d11";
    }
    if (std::strcmp(name, "vk") == 0 || std::strcmp(name, "vulkan") == 0) return "vk";
    return "sw";
}

}} // namespace jishi::render

#endif // RENDER_BACKEND_H
