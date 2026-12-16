# 第三方库静态链接配置
# 所有库已预先编译好，直接链接，不使用 ExternalProject_Add

# ===================================================================
# 平台差异：
#   Linux —— 使用源码编译并安装到 MNP_DEPS_PREFIX 的共享库（默认 /opt/mnp）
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
    # ---- Linux：依赖统一源码编译安装到 MNP_DEPS_PREFIX（默认 /opt/mnp）----
    # third_party/ 下的预编译 .a 已淘汰：它们引用了高版本 glibc 才导出的符号
    # （如 __isoc23_strtol，glibc 2.38+），在低基线目标机上链接失败；且版本
    # 固定在少数几个老版本，无法跟随上游安全更新。
    if(NOT DEFINED MNP_DEPS_PREFIX)
        set(MNP_DEPS_PREFIX "/opt/mnp" CACHE PATH "第三方依赖安装前缀（源码编译产物）")
    endif()
    set(THIRD_PARTY_INSTALL_PREFIX "${MNP_DEPS_PREFIX}")

    # 共享库文件路径（ELF 的 SONAME 由链接器记录，运行时由 LD_LIBRARY_PATH 定位）
    set(LIBASS_LIBRARY     "${MNP_DEPS_PREFIX}/lib/libass.so")
    set(FREETYPE_LIBRARY   "${MNP_DEPS_PREFIX}/lib/libfreetype.so")
    set(FRIBIDI_LIBRARY    "${MNP_DEPS_PREFIX}/lib/libfribidi.so")
    set(HARFBUZZ_LIBRARY   "${MNP_DEPS_PREFIX}/lib/libharfbuzz.so")
    set(FONTCONFIG_LIBRARY "${MNP_DEPS_PREFIX}/lib/libfontconfig.so")

    # Include 路径
    set(LIBASS_INCLUDE_DIR     "${MNP_DEPS_PREFIX}/include")
    set(FREETYPE_INCLUDE_DIR   "${MNP_DEPS_PREFIX}/include/freetype2")
    set(FRIBIDI_INCLUDE_DIR    "${MNP_DEPS_PREFIX}/include")
    set(HARFBUZZ_INCLUDE_DIR   "${MNP_DEPS_PREFIX}/include/harfbuzz")
    set(FONTCONFIG_INCLUDE_DIR "${MNP_DEPS_PREFIX}/include")

    # 传递依赖（expat/zlib/png/brotli/lzma）也走同一前缀，避免混用系统旧版
    link_directories("${MNP_DEPS_PREFIX}/lib")

    # ---- 依赖存在性自检（Batch 29）----
    # 以前缺件要等链接期才报 `cannot find -lass` / undefined reference，信息晚且难追；
    # 在这里配置期直接点名缺哪个文件、该跑什么。只查本文件自己声明的 5 个主库。
    if(NOT CMAKE_SCRIPT_MODE_FILE)
        set(_MNP_MISSING_DEPS "")
        foreach(_mnp_lib IN ITEMS libass.so libfreetype.so libfribidi.so libharfbuzz.so libfontconfig.so)
            if(NOT EXISTS "${MNP_DEPS_PREFIX}/lib/${_mnp_lib}")
                list(APPEND _MNP_MISSING_DEPS "${MNP_DEPS_PREFIX}/lib/${_mnp_lib}")
            endif()
        endforeach()
        if(_MNP_MISSING_DEPS)
            message(FATAL_ERROR
                "第三方依赖缺件（MNP_DEPS_PREFIX=${MNP_DEPS_PREFIX}）：\n  ${_MNP_MISSING_DEPS}\n"
                "先运行 scripts/build_linux_deps.sh 编译依赖，或用 -DMNP_DEPS_PREFIX=<已装前缀> 指向现有安装。")
        endif()
    endif()
endif()
