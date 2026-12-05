// D3D11 着色器编译与 DXBC 磁盘缓存（自 d3d11_renderer.cpp 迁出）。
#ifdef _WIN32

#include "d3d11_renderer_internal.h"
#include "core/config/mnp_env.h"
#include "util/log.h"

#include <cstdio>
#include <cstring>
#include <direct.h>
#include <string>
#include <vector>

#include <d3dcompiler.h>

#pragma comment(lib, "d3dcompiler.lib")

namespace {

// =====================================================================
// D3D11 侧的 DXBC 磁盘缓存 —— #48-B 在 GL 那边做过同一件事，这里补上后端
//
// 为什么值得做（不是"再试一次挪位置"）：实测 `build_resources` 里
// `compile_shaders` = **52.0 / 53.1 / 56.8 ms**（三跑，散布 5ms），其余两半是 0.3ms 与 0.0ms。
// 也就是说每次启动都在把**同一份** `g_d3d11_hlsl` 用 D3DCompile 编四遍。
// D3DCompile 的输出是 DXBC 字节码，可以直接落盘、下次喂 CreateVertexShader/CreatePixelShader
// ⇒ 这 53ms 是**省掉的**，不是 #88 那种"挪个位置、总量不变"（那条已被 12 对配对否证）。
//
// 开关与目录沿用 GL 那一套，不新造概念：`MNP_SHADER_CACHE=0` 关、
// `MNP_SHADER_CACHE_DIR` 覆盖目录（**门禁必须指到自己的目录**，不许写用户的 %LOCALAPPDATA%）。
//
// 键里必须带 d3dcompiler 的版本：DXBC 是**编译器产物**，换 DLL 版本不保证还能吃。
// 命中但驱动拒绝这块字节码 ⇒ 删文件、退回编译再来一次——"缓存坏了"永远不许变成"没画面"。
// =====================================================================
unsigned long long dxbc_fnv(const char* s, unsigned long long h) {
    for (; *s; ++s) { h ^= (unsigned char)*s; h *= 1099511628211ULL; }
    return h;
}

void dxbc_key(D3D11Backend* b, const char* entry, const char* profile, char* out, size_t n) {
    unsigned long long h = 1469598103934665603ULL;
    h = dxbc_fnv(g_d3d11_hlsl, h);                       // 源码变 ⇒ 键变（不需要手工 bump）
    h = dxbc_fnv(entry, h);
    h = dxbc_fnv(profile, h);
    // 键里**不放** d3dcompiler 版本：`D3DCompilerGetVersion` 在本工程的头/库组合里不可见
    //（试过，C3861），而版本漂移本来就有更硬的兜底——换编译器产出的 DXBC 若被驱动拒绝，
    // build_shader 会删掉这个文件重新编译一次（那条路径由门禁的"毁缓存"反证覆盖）。
    snprintf(out, n, "%s/d3d11_%s_%s_%016llx.dxbc", b->dxbc_dir, entry, profile, h);
}

// 读一个缓存文件到 buf。返回 1=成功、0=没有这个文件（首次运行，不算拒绝）、
// -1=**读到了但结构不对**（截断/不是 DXBC 容器/尾部填充）——这三种情况必须分开计数，
// 否则"第一次跑全是 miss"会被读成"缓存一直在被拒绝"。
//
// DXBC 容器头（实测本机 d3dcompiler 产物，别凭记忆改偏移）：
//   0x00 'DXBC'  magic · 0x04 16 字节校验和 · 0x14 版本(1) · **0x18 FileLength** ·
//   0x1C 元素个数 · 0x20 起是元素表
// 所以"整文件长度必须等于 0x18 处那个数"就能挡住截断与尾部填充。
int dxbc_read(const char* path, std::vector<unsigned char>& buf) {
    FILE* f = fopen(path, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (sz < 32 || sz > (8L << 20)) { fclose(f); return -1; }
    buf.resize((size_t)sz);
    size_t got = fread(buf.data(), 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz) return -1;
    if (memcmp(buf.data(), "DXBC", 4) != 0) return -1;
    unsigned int total = 0;
    memcpy(&total, buf.data() + 0x18, 4);
    if (total != (unsigned int)sz) return -1;   // 截断/尾部填充都在这一步被拒
    return 1;
}

void dxbc_write(const char* path, const void* data, size_t n) {
    // 【复审修复】先写临时文件再原子替换：多进程同时冷启动时旧实现可能让
    // 读者看到等长的半写文件（GL 侧一直是 tmp+rename）。
    char tmp[600];
    const int k = snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    if (k < 0 || (size_t)k >= sizeof(tmp)) {
        FILE* f = fopen(path, "wb");
        if (!f) return;
        fwrite(data, 1, n, f);
        fclose(f);
        return;
    }
    FILE* f = fopen(tmp, "wb");
    if (!f) return;
    const size_t wrote = fwrite(data, 1, n, f);
    fclose(f);
    if (wrote != n) { remove(tmp); return; }
#ifdef _WIN32
    if (!MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) remove(tmp);
#else
    if (rename(tmp, path) != 0) remove(tmp);
#endif
}

void dxbc_drop(const char* path) { remove(path); }

// 编译（或取缓存）一个入口点并直接建出 shader 对象。pv/pp 恰好给一个。
// 决定缓存目录与开关。目录**单独一个子目录** shaders_d3d11：GL 那边的 program binary
// 与这里的 DXBC 是两种格式，混在一个目录里迟早互相吃到对方的文件。
// 拼接缓存路径并检查截断（与 gl_renderer.c 的 progbin_join 同一纪律）：snprintf 不会越界，
// 但截断后的目录不是用户指定的那个——静默用错目录比没有缓存更难查。超长 ⇒ 关缓存并说明。
static int dxbc_join(char* dst, size_t cap, const char* a, const char* b) {
    const int n = snprintf(dst, cap, "%s%s", a, b);
    return (n < 0 || (size_t)n >= cap) ? -1 : 0;
}

// 逐级建目录（等价 mkdir -p）：只建最后一级在父目录不存在时会静默失败。
static void dxbc_mkdirs(char* path) {
    for (char* p = path + 1; *p; ++p) {
        if (*p == '/' || *p == '\\') {
            char save = *p;
            *p = '\0';
            _mkdir(path);
            *p = save;
        }
    }
    _mkdir(path);
}

void dxbc_init_impl(D3D11Backend* b) {
    if (b->dxbc_inited) return;      // 一个进程里只说一次（attach/自建两条路都会调）
    b->dxbc_inited = true;
    b->dxbc_ok = false;
    b->dxbc_dir[0] = '\0';
    const char* off = mnp_env("MNP_SHADER_CACHE");
    if (off && off[0] == '0') {
        MNP_LOGD_OUT("D3D11", "dxbc_cache.disabled reason=MNP_SHADER_CACHE_0");
        return;
    }
    const char* base = mnp_env("MNP_SHADER_CACHE_DIR");
    if (base && *base) {
        // 显式指定也要**再套一层 d3d11**：`MNP_SHADER_CACHE_DIR` 是 GL 那边先用的开关，
        // 它把给定目录当最终目录用；DXBC 与 GL program binary 是两种格式，
        // 共用一个目录迟早互相吃到对方的文件。门禁删掉外层目录仍然能毁掉这一套。
        if (dxbc_join(b->dxbc_dir, sizeof(b->dxbc_dir), base, "/d3d11") < 0) {
            MNP_LOGW_ERR("D3D11", "dxbc_cache.disabled reason=cache_dir_env_too_long");
            b->dxbc_dir[0] = '\0';
            return;
        }
    } else {
        const char* c = getenv("LOCALAPPDATA");
        if (!c || !*c) c = getenv("APPDATA");
        if (!c || !*c) {
            MNP_LOGW_ERR("D3D11", "dxbc_cache.disabled reason=no_writable_cache_root");
            return;
        }
        char root[400];
        if (dxbc_join(root, sizeof(root), c, "/jishi_player") < 0) {
            MNP_LOGW_ERR("D3D11", "dxbc_cache.disabled reason=cache_root_too_long");
            return;
        }
        dxbc_mkdirs(root);
        if (dxbc_join(b->dxbc_dir, sizeof(b->dxbc_dir), root, "/shaders_d3d11") < 0) {
            MNP_LOGW_ERR("D3D11", "dxbc_cache.disabled reason=cache_dir_too_long");
            b->dxbc_dir[0] = '\0';
            return;
        }
    }
    dxbc_mkdirs(b->dxbc_dir);        // 已存在/EEXIST 都无所谓
    b->dxbc_ok = true;
    MNP_LOGD_OUT("D3D11", "着色器 DXBC 缓存: 开（目录=%s）", b->dxbc_dir);
}

bool build_shader(D3D11Backend* b, const char* entry, const char* profile,
                  ID3D11VertexShader** pv, ID3D11PixelShader** pp) {
    char path[700];
    path[0] = '\0';
    if (b->dxbc_ok) dxbc_key(b, entry, profile, path, sizeof(path));

    for (int attempt = 0; attempt < 2; attempt++) {
        // 第一次尝试走缓存（如果有）；第二次 attempt=1 强制编译
        ID3DBlob* blob = nullptr;
        bool cached = false;
        if (attempt == 0 && path[0]) {
            std::vector<unsigned char> buf;
            const int rd = dxbc_read(path, buf);
            if (rd == 1) {
                if (SUCCEEDED(D3DCreateBlob((SIZE_T)buf.size(), &blob)) && blob) {
                    memcpy(blob->GetBufferPointer(), buf.data(), buf.size());
                    cached = true;
                    b->dxbc_hit++;
                } else {
                    if (blob) { blob->Release(); blob = nullptr; }
                    b->dxbc_reject++;
                }
            } else if (rd < 0) {
                b->dxbc_reject++;      // 文件在但结构不对 ⇒ 记拒绝，然后照常编译并覆写
            }
        }
        if (!blob) {
            ID3DBlob* err = nullptr;
            const HRESULT hr = D3DCompile(g_d3d11_hlsl, strlen(g_d3d11_hlsl), "d3d11_video.hlsl",
                                          nullptr, nullptr, entry, profile, 0, 0, &blob, &err);
            if (FAILED(hr)) {
                MNP_LOGE_ERR("D3D11", "shader.compile_failed entry=%s profile=%s error=%s",
                             entry, profile,
                             (err && err->GetBufferSize()) ? (const char*)err->GetBufferPointer() : "?");
                if (err) err->Release();
                if (blob) { blob->Release(); blob = nullptr; }
                b->dxbc_miss++;
                return false;
            }
            if (err) err->Release();
            b->dxbc_miss++;
            if (path[0] && blob) {
                dxbc_write(path, blob->GetBufferPointer(), blob->GetBufferSize());
            }
        }
        const void* code = blob->GetBufferPointer();
        const SIZE_T bytes = blob->GetBufferSize();
        HRESULT hr = pv ? b->dev->CreateVertexShader(code, bytes, nullptr, pv)
                        : b->dev->CreatePixelShader(code, bytes, nullptr, pp);
        blob->Release();
        if (SUCCEEDED(hr)) return true;
        if (cached && attempt == 0) {
            // 缓存里的 DXBC 被驱动拒绝 ⇒ 删掉它，下一轮循环重新编译并覆写
            MNP_LOGW_ERR("D3D11", "dxbc_cache.rejected_by_driver entry=%s action=recompile", entry);
            dxbc_drop(path);
            path[0] = '\0';
            continue;
        }
        MNP_LOGE_ERR("D3D11", "shader.create_failed entry=%s profile=%s hr=0x%08lx",
                     entry, profile, (unsigned long)hr);
        return false;
    }
    return false;
}

bool compile_shaders_impl(D3D11Backend* b) {
    bool ok = build_shader(b, "vs_main", "vs_5_0", &b->vs, nullptr) &&
              build_shader(b, "ps_main", "ps_5_0", nullptr, &b->ps);
    if (!ok) return false;

    // 覆盖层/字幕 shader 编译不过 ⇒ 视频层照画、那一层没有，但**必须说出来一次**
    //（静默缺一层与"这层不存在"是两回事；见 log_once_no_overlay 的教训）
    if (!build_shader(b, "ps_layer", "ps_5_0", nullptr, &b->ps_layer) || !b->ps_layer) {
        b->ps_layer = nullptr;
        MNP_LOGW_ERR("D3D11", "overlay.shader_unavailable scope=osd,progress,spectrum "
                     "action=video_only");
    }
    if (!build_shader(b, "ps_sub", "ps_5_0", nullptr, &b->ps_sub) || !b->ps_sub) {
        b->ps_sub = nullptr;
        MNP_LOGW_ERR("D3D11", "subtitle.shader_unavailable action=no_subtitle_layer");
    }
    // 两遍 scaler 的水平遍（独立入口点）。失败只关 2pass，不影响单遍。
    if (!build_shader(b, "ps_hscale", "ps_5_0", nullptr, &b->ps_hscale) || !b->ps_hscale) {
        b->ps_hscale = nullptr;
        MNP_LOGW_ERR("D3D11", "scale.hscale_shader_unavailable action=fallback_single_pass");
    }
    // 三个计数就是这条缓存的自证：`miss=4` = 一次都没命中（缓存没生效或被毁），
    // `hit=4` = 四个入口点全部跳过 D3DCompile，`reject>0` = 读到了不该读的东西。
    // 门禁读这一行，不读"看起来快了"。
    MNP_LOGD_OUT("D3D11", "DXBC 缓存 hit=%d miss=%d reject=%d ok=%d",
                 b->dxbc_hit, b->dxbc_miss, b->dxbc_reject, (int)b->dxbc_ok);
    return true;
}

}  // namespace

void dxbc_init(D3D11Backend* b) { dxbc_init_impl(b); }
bool compile_shaders(D3D11Backend* b) { return compile_shaders_impl(b); }

#endif  // _WIN32
