#ifndef MNP_VERSION_H
#define MNP_VERSION_H

/* =====================================================================
 * 【libmnp 客户端 API 版本】仿 mpv 的 MPV_CLIENT_API_VERSION：
 *   version = (major << 16) | minor
 *
 * 兼容规则（与 mpv 相同）：
 *   - major 相同 ⇒ ABI 兼容：只允许**尾部追加**结构体字段 / 新增函数，
 *     不得重排、删除或改变已有字段类型（MnpPlayerState 等结构体首字段
 *     必须是 abi_version，且由库回填）。
 *   - minor 只增不改：调用方编译时用 MNP_CLIENT_API_VERSION，运行时用
 *     mnp_client_api_version() 读库版本；要求 major 相等且运行时 minor
 *     >= 编译时 minor（MNP_CLIENT_API_COMPATIBLE）。
 *   - 破坏性变更 ⇒ major+1，并以新的库文件名发布（libmnp-2.dll），
 *     新旧库允许共存。
 * ===================================================================== */

#ifdef __cplusplus
extern "C" {
#endif

#define MNP_CLIENT_API_MAJOR 1
#define MNP_CLIENT_API_MINOR 0
#define MNP_CLIENT_API_VERSION \
    ((MNP_CLIENT_API_MAJOR << 16) | (MNP_CLIENT_API_MINOR))

/* 运行时库的客户端 API 版本（= (major<<16)|minor）。 */
int mnp_client_api_version(void);

/* 运行时库能否满足"用 build_version 编译的调用方"：
 * major 必须相等，且运行时 minor >= 编译时 minor。 */
#define MNP_CLIENT_API_COMPATIBLE(runtime_version)                     \
    ((((runtime_version) >> 16) == MNP_CLIENT_API_MAJOR) &&            \
     (((runtime_version) & 0xFFFF) >= MNP_CLIENT_API_MINOR))

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* MNP_VERSION_H */
