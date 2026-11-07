#ifndef JISHI_PIPELINE_PATH_TAG_H
#define JISHI_PIPELINE_PATH_TAG_H

// 【#91】顶栏那个解码路径短标签（"[HW·零拷贝]" 那一格）单独成 TU 的唯一理由：
// 它能被单元测试钉死。
//
// 它原来是一段就地写的三元表达式，只把 transfer mode **2**（GL interop）认成"零拷贝"，
// 于是 R-P2b 新增的 mode **3**（D3D11 后端同 API 直采）掉进 else ⇒ 在 Windows 默认路径上，
// 明明是"帧留在显存、连跨 API 共享都没有"，屏幕上却写着 "HW·DtoH"（每帧回拷内存）。
// 同一场播放里 `[DECODE] 结论` 那行是对的（它另写了一份 xfer 映射），两个派生标签读同一个
// int 却给出相反结论——用户据此判断"零拷贝没了"，而实际什么都没变。
//
// 口径与 decoder.h:52-55 的枚举注释一一对应：0=同步 DtoH、1=pinned 异步 DtoH、
// 2=GL interop 零拷贝、3=同 API 直采零拷贝。纯函数、无副作用、不读全局。

namespace jishi { namespace pipeline {

inline const char* mnpPathTag(bool hw_decoding, int transfer_mode) {
    if (!hw_decoding) return "SW";
    if (transfer_mode == 2 || transfer_mode == 3) return "HW·零拷贝";
    return transfer_mode == 1 ? "HW·pinned" : "HW·DtoH";
}

}} // namespace jishi::pipeline

#endif  // JISHI_PIPELINE_PATH_TAG_H
