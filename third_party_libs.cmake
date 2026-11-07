# 第三方库静态链接配置
# 所有库已预先编译好，直接链接，不使用 ExternalProject_Add

# ===================================================================
# 平台差异：
#   Linux —— 使用项目内 third_party/ 预编译 .a（历史布局，保持不变）
#   Windows —— 由 vcpkg 提供（方案A：MSVC + vcpkg，triplet x64-windows-static-md）
#             安装方式见 scripts/setup_windows_deps.sh
#             vcpkg toolchain 已把 installed/<triplet>/{include,lib}
#             注入 CMAKE_PREFIX_PATH，因此此处只需给**库名**，CMake 自动定位。
# ===================================================================

if(WIN32)
    # ---- Windows：vcpkg 库（只给名字，路径由 toolchain 解析）----
    set(LIBASS_LIBRARY     ass)
    set(FREETYPE_LIBRARY   freetype)
    set(FRIBIDI_LIBRARY    fribidi)
    set(HARFBUZZ_LIBRARY  harfbuzz)
    set(FONTCONFIG_LIBRARY fontconfig)

    # include 目录由 vcpkg 注入，置空以免覆盖 / 拼接出错误路径
    set(LIBASS_INCLUDE_DIR     "")
    set(FREETYPE_INCLUDE_DIR   "")
    set(FRIBIDI_INCLUDE_DIR    "")
    set(HARFBUZZ_INCLUDE_DIR   "")
    set(FONTCONFIG_INCLUDE_DIR "")

    # 供根 CMakeLists 拼接字体配置路径等（Windows 下不使用）
    set(THIRD_PARTY_INSTALL_PREFIX "")
else()
    set(THIRD_PARTY_INSTALL_PREFIX "${CMAKE_SOURCE_DIR}/third_party")

    # 静态库文件路径
    set(LIBASS_LIBRARY     "${THIRD_PARTY_INSTALL_PREFIX}/libass/lib/libass.a")
    set(FREETYPE_LIBRARY   "${THIRD_PARTY_INSTALL_PREFIX}/freetype/lib/libfreetype.a")
    set(FRIBIDI_LIBRARY    "${THIRD_PARTY_INSTALL_PREFIX}/fribidi/lib/libfribidi.a")
    set(HARFBUZZ_LIBRARY   "${THIRD_PARTY_INSTALL_PREFIX}/harfbuzz/lib/libharfbuzz.a")
    set(FONTCONFIG_LIBRARY "${THIRD_PARTY_INSTALL_PREFIX}/fontconfig/lib/libfontconfig.a")

    # Include 路径
    set(LIBASS_INCLUDE_DIR     "${THIRD_PARTY_INSTALL_PREFIX}/libass/include")
    set(FREETYPE_INCLUDE_DIR   "${THIRD_PARTY_INSTALL_PREFIX}/freetype/include/freetype2")
    set(FRIBIDI_INCLUDE_DIR    "${THIRD_PARTY_INSTALL_PREFIX}/fribidi/include")
    set(HARFBUZZ_INCLUDE_DIR   "${THIRD_PARTY_INSTALL_PREFIX}/harfbuzz/include/harfbuzz")
    set(FONTCONFIG_INCLUDE_DIR "${THIRD_PARTY_INSTALL_PREFIX}/fontconfig/include")
endif()
