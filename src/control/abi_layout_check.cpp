// 【修改333】C ABI 布局守卫：随 libmnp/mnp_render 一起编译，
// 即使不构建测试目标，结构体布局一旦被改动也会在编译期报错。
// 规则：只允许尾部追加字段；破坏性变更必须升 MNP_CLIENT_API_MAJOR。
#include "control/mnp_player.h"
#include "control/mnp_render.h"
#include "mnp/version.h"

#include <cstddef>

#define MNP_CHECK_OFF(T, F, V)                                                \
    static_assert(offsetof(T, F) == (V),                                      \
                  #T "." #F " 偏移变了（ABI 破坏，必须升 major）")

MNP_CHECK_OFF(MnpPlayerState, abi_version, 0);
MNP_CHECK_OFF(MnpPlayerState, position, 8);
MNP_CHECK_OFF(MnpPlayerState, duration, 16);
MNP_CHECK_OFF(MnpPlayerState, paused, 24);
MNP_CHECK_OFF(MnpPlayerState, eof, 28);
MNP_CHECK_OFF(MnpPlayerState, volume, 32);
MNP_CHECK_OFF(MnpPlayerState, speed, 40);
MNP_CHECK_OFF(MnpPlayerState, width, 48);
MNP_CHECK_OFF(MnpPlayerState, height, 52);
MNP_CHECK_OFF(MnpPlayerState, audio_device, 56);
MNP_CHECK_OFF(MnpPlayerState, error, 184);
static_assert(sizeof(MnpPlayerState) == 440, "MnpPlayerState 大小变了");

MNP_CHECK_OFF(MnpRenderSinkCaps, abi_version, 0);
MNP_CHECK_OFF(MnpRenderSinkCaps, kind, 4);
MNP_CHECK_OFF(MnpRenderSinkCaps, flags, 8);
MNP_CHECK_OFF(MnpRenderSinkCaps, active_flags, 12);
MNP_CHECK_OFF(MnpRenderSinkCaps, renderer, 16);
MNP_CHECK_OFF(MnpRenderSinkCaps, vendor, 144);
static_assert(sizeof(MnpRenderSinkCaps) == 272, "MnpRenderSinkCaps 大小变了");

static_assert(MNP_CLIENT_API_COMPATIBLE(MNP_CLIENT_API_VERSION),
              "库版本必须与编译期版本兼容");
