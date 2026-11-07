// =====================================================================
// 【修改411】SDK 构建标识
//
// 为什么单独一个编译单元：mnp_player.cpp 同时编进 player_core（player 也链它），
// 而 MNP_BUILD_HEAD 只注入 SDK 目标（libmnp），写在那里会因宏未定义编译失败。
// 本文件**只**属于 libmnp 源列表，保证字符串一定落在 libmnp.so / libmnp-1.dll
// 的只读段里；宿主 `strings <lib> | grep head=` 即可确认加载的是哪份库。
//
// 不新增函数 API：这是外部链接的只读数据符号，不需要头文件声明，也不进 .def。
// =====================================================================
extern "C" const char mnp_sdk_build_head[] = "head=" MNP_BUILD_HEAD;
