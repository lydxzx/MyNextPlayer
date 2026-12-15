// =====================================================================
// Windows：把编进 exe 的 vulkan-1.dll 释放到本进程专属目录并加载
//
// 为什么不是静态链接：vcpkg 的 vulkan-loader 端口固定 dynamic，上游
// loader/CMakeLists.txt 在 Windows 分支写死 add_library(vulkan SHARED)，
// 唯一静态开关 APPLE_STATIC_LOADER 只对 macOS 生效。所以只能把 DLL 当
// 二进制资源和 exe 一起发。
//
// 释放位置与清理：
//   %TEMP%\mnpXXXX.tmp（先取唯一名再转成目录）\vkXXXX.dll
//   —— 目录与文件名都带随机段，避免多实例互相覆盖、也不落在 %TEMP% 根目录。
//   文件以 FILE_FLAG_DELETE_ON_CLOSE 打开并一直持有句柄：DLL 映射期间删除
//   会延后到进程退出、模块卸载、句柄关闭之后，因此退出后不留文件与目录。
//
// 失败语义：释放或加载失败时返回 false，只告警不阻断。链接侧有
// /DELAYLOAD:vulkan-1.dll，系统装了 loader 的机器照常可用；两者都没有时
// 该机器 VK 后端不可用，D3D11/OpenGL 不受影响。
// =====================================================================

#ifdef _WIN32

#include <windows.h>

#include <atomic>
#include <cstdlib>
#include <string>

#include "platform/vk_loader_win32.h"
#include "util/log.h"

namespace {

// 与构建期生成的 vulkan_dll.rc 中的资源 ID 保持一致。
constexpr int kIdrVulkanDll = 1001;

// 加载成功后故意不开：delete-on-close 依赖这个句柄活到进程结束。
HANDLE g_extracted_handle = nullptr;
HMODULE g_loader_module = nullptr;
std::wstring g_extract_dir;
// 进入次数：失败允许重试；成功后再进入由守卫短路（P2-S5 重入守卫实测口径）。
std::atomic<int> g_preload_entries{0};

// 退出收尾：delete-on-close 只保证文件消失，空目录要单独删。
// 先卸载模块——delay-load 首次真正调用时会再 LoadLibrary 一次（引用计数 +1），
// 所以循环释放到手柄无效为止；文件删除落地后目录才会变空。
void cleanupExtractedLoader() {
    if (g_loader_module) {
        while (FreeLibrary(g_loader_module)) {
        }
        g_loader_module = nullptr;
    }
    if (g_extracted_handle) {
        CloseHandle(g_extracted_handle);
        g_extracted_handle = nullptr;
    }
    if (!g_extract_dir.empty()) {
        RemoveDirectoryW(g_extract_dir.c_str());
        g_extract_dir.clear();
    }
}

std::wstring tempRoot() {
    wchar_t buf[MAX_PATH + 1] = {};
    const DWORD n = GetTempPathW(MAX_PATH, buf);
    if (n == 0 || n > MAX_PATH) return std::wstring();
    return std::wstring(buf, n);
}

void removeQuietly(const std::wstring& file, const std::wstring& dir) {
    if (!file.empty()) DeleteFileW(file.c_str());
    if (!dir.empty()) RemoveDirectoryW(dir.c_str());
}

void logFailure(const char* reason, DWORD err) {
    MNP_LOGW_STREAM_ERR("VK", "vk.loader state=failed reason=" << reason
                        << " error=" << err);
}

}  // namespace

namespace jishi { namespace platform {

bool preloadEmbeddedVulkanLoader() {
    // P2-S5 重入守卫：已成功加载后二次进入直接短路，不再重复释放内嵌 DLL、
    // 重复 LoadLibrary（旧实现会覆盖 g_loader_module/句柄/目录，第一份模块泄漏）。
    if (g_loader_module) {
        return true;
    }
    ++g_preload_entries;
    HMODULE self = GetModuleHandleW(nullptr);
    // rc 里的 RCDATA 编译成数值类型 10（RT_RCDATA），所以这里用 MAKEINTRESOURCEW。
    HRSRC res = FindResourceW(self, MAKEINTRESOURCEW(kIdrVulkanDll),
                              MAKEINTRESOURCEW(10));
    if (!res) {
        logFailure("resource_missing", GetLastError());
        return false;
    }
    HGLOBAL block = LoadResource(self, res);
    const void* data = block ? LockResource(block) : nullptr;
    const DWORD size = SizeofResource(self, res);
    if (!data || size == 0) {
        logFailure("resource_empty", GetLastError());
        return false;
    }

    const std::wstring root = tempRoot();
    if (root.empty()) {
        logFailure("temp_path", GetLastError());
        return false;
    }

    // GetTempFileNameW 保证唯一：先拿到唯一文件名，删掉后把同名路径当目录用。
    wchar_t unique[MAX_PATH + 1] = {};
    if (!GetTempFileNameW(root.c_str(), L"mnp", 0, unique)) {
        logFailure("temp_name", GetLastError());
        return false;
    }
    const std::wstring dir(unique);
    DeleteFileW(dir.c_str());
    if (!CreateDirectoryW(dir.c_str(), nullptr)) {
        logFailure("create_dir", GetLastError());
        return false;
    }

    // 文件名沿用同一段随机串（mnpXXXX.tmp → mnpXXXX.dll），避免固定名。
    std::wstring stem = dir.substr(dir.find_last_of(L'\\') + 1);
    const size_t dot = stem.find_last_of(L'.');
    if (dot != std::wstring::npos) stem.resize(dot);
    const std::wstring dll_path = dir + L"\\" + stem + L".dll";

    HANDLE writer = CreateFileW(dll_path.c_str(), GENERIC_WRITE, 0, nullptr,
                                CREATE_ALWAYS, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (writer == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        removeQuietly(dll_path, dir);
        logFailure("create_file", err);
        return false;
    }
    const BYTE* bytes = static_cast<const BYTE*>(data);
    DWORD written = 0;
    bool ok = WriteFile(writer, bytes, size, &written, nullptr) != 0 && written == size;
    const DWORD write_err = ok ? 0 : GetLastError();
    CloseHandle(writer);
    if (!ok) {
        removeQuietly(dll_path, dir);
        logFailure("write_file", write_err);
        return false;
    }

    // 先打开并持有句柄再加载：这样从映射建立到进程退出，文件始终带着删除标记。
    HANDLE keep = CreateFileW(dll_path.c_str(), GENERIC_READ | DELETE,
                              FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                              OPEN_EXISTING, FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (keep == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        removeQuietly(dll_path, dir);
        logFailure("open_delete_on_close", err);
        return false;
    }

    HMODULE mod = LoadLibraryW(dll_path.c_str());
    if (!mod) {
        const DWORD err = GetLastError();
        CloseHandle(keep);          // 触发删除标记
        removeQuietly(dll_path, dir);
        logFailure("load_library", err);
        return false;
    }

    // 记录三样东西给退出收尾：模块句柄（要卸载）、文件句柄（持有删除标记）、
    // 目录（模块卸载后才会变空，届时才能删掉）。
    g_loader_module = mod;
    g_extracted_handle = keep;
    g_extract_dir = dir;
    std::atexit(cleanupExtractedLoader);

    MNP_LOGI_STREAM_OUT("VK", "vk.loader state=ready source=embedded bytes=" << size);
    return true;
}

bool vkLoaderEmbeddedLoaded() { return g_loader_module != nullptr; }
int vkLoaderPreloadEntryCount() { return g_preload_entries.load(); }
void* vkLoaderEmbeddedModuleHandle() { return g_loader_module; }

}}  // namespace jishi::platform

#endif /* _WIN32 */
