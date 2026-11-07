#ifndef RENDER_D3D11_SELFTEST_H
#define RENDER_D3D11_SELFTEST_H

// 【第9章 R 项 / P2a】D3D11 呈现路径自检（仅 Windows）
//
// 为什么先做自检而不是直接上视频：R-P2 要在一个已有 GL 上下文的 HWND 上再建
// "设备 + 交换链 + 呈现 + 回读"这套地基。这几步里任何一步静默失败（DXGI 格式不支持、
// flip 模型被驱动拒、回读拿到的是上一帧），后面接视频时都只会表现为"画面不对"，
// 归因成本极高（本项目在 interop 上吃过两次：修改69 的 dump 不生成、修改129 的跨适配器
// 63% 色差）。所以先用**已知颜色**把通路验通：Clear→CopyResource→Map 读回比对→Present。
//
// 结果只打一行日志（供 bench/verify_r_d3d11.sh 判），不改变任何渲染行为：
// 自检在 GL 上下文创建**之前**跑完并释放全部 D3D11 资源。
//
// 返回 0=通过，非 0=失败（失败不致命，调用方继续走 GL 路径）。
#ifdef __cplusplus
extern "C" {
#endif

int mnp_d3d11_selftest_run(void* hwnd, int width, int height);

#ifdef __cplusplus
}
#endif

#endif  // RENDER_D3D11_SELFTEST_H
