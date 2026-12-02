# ============================================================================
# fcc_pdf_plugin.dll — fcc PDF 文件格式插件 (PDFium 渲染)
# 独立工程: 参照主工程 src/plugins/plugin_cmake.cmake 的插件构建约定
#   - /MT 运行时 + /utf-8 /W1 /EHa + NOMINMAX
#   - WINDOWS_EXPORT_ALL_SYMBOLS OFF + 显式导出 fcc_plugin_get_api
#   - DLL 输出到本仓库 build/plugins/ (fcc 添加本地扩展指向该目录; 宿主
#     对插件目录 SetDllDirectory, 同目录的 pdfium.dll 依赖可解析)
# ============================================================================
cmake_minimum_required(VERSION 3.16)
project(fcc_pdf_plugin LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ============================================================================
# 版本号自动递增 (参考主工程 fcc CMakeLists.txt 版本机制)
# 格式: major.minor.build (如 0.2.001, build 段固定 3 位零填充)
# 规则: 每次构建(configure) build+1, build 达 999 时归 1 并 minor+1
# 版本文件 build/plugin_build_version.txt (学 fcc #2579 教训不用裸 "VERSION"
#   名, 避免与 <version> 头冲突; 该文件不进 git, 丢失时重新 seed):
#   - 不存在时从 git tag 取最新 d.d.ddd 版本号 seed;
#   - 无 tag 用默认 0.2.000 → 首次构建 = 0.2.001
# NOTE: message() 文案保持纯 ASCII (fcc #2366: MSBuild ZERO_CHECK 管道按
#   GBK 解码 UTF-8 中文会乱码, ASCII 在任何代码页下无损)
# ============================================================================
set(PDF_VERSION_FILE "${CMAKE_CURRENT_SOURCE_DIR}/build/plugin_build_version.txt")
if(NOT EXISTS "${PDF_VERSION_FILE}")
    # 首次构建或 build 目录被清理: 用 git tag 最新 d.d.d 版本号初始化 seed
    execute_process(
        COMMAND git tag --sort=-v:refname
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        OUTPUT_VARIABLE _git_tags
        ERROR_QUIET
    )
    string(REPLACE "\n" ";" _tag_list "${_git_tags}")
    foreach(_tag IN LISTS _tag_list)
        string(STRIP "${_tag}" _tag)
        if(_tag MATCHES "^[0-9]+\\.[0-9]+\\.[0-9]+$")
            file(WRITE "${PDF_VERSION_FILE}" "${_tag}\n")
            message(STATUS "Version: seeded build/plugin_build_version.txt from git tag ${_tag}")
            break()
        endif()
    endforeach()
endif()
if(NOT EXISTS "${PDF_VERSION_FILE}")
    file(WRITE "${PDF_VERSION_FILE}" "0.2.000\n")
    message(STATUS "Version: seeded build/plugin_build_version.txt from default 0.2.000")
endif()
file(READ "${PDF_VERSION_FILE}" _ver_raw)
string(STRIP "${_ver_raw}" _ver_raw)
string(REGEX MATCH "^([0-9]+)\\.([0-9]+)\\.([0-9]+)$" _ver_match "${_ver_raw}")
if(_ver_match)
    set(_ver_major "${CMAKE_MATCH_1}")
    set(_ver_minor "${CMAKE_MATCH_2}")
    set(_ver_build "${CMAKE_MATCH_3}")
    # 去前导零: 文件中 build 段为 3 位零填充(如 "066"), 防 math() 八进制歧义
    # (REGEX REPLACE 会覆写 CMAKE_MATCH_*, 须先转存再替换)
    string(REGEX REPLACE "^0+([0-9])" "\\1" _ver_major "${_ver_major}")
    string(REGEX REPLACE "^0+([0-9])" "\\1" _ver_minor "${_ver_minor}")
    string(REGEX REPLACE "^0+([0-9])" "\\1" _ver_build "${_ver_build}")
    math(EXPR _ver_new_build "${_ver_build} + 1")
    if(_ver_new_build GREATER 999)
        set(_ver_new_build 1)
        math(EXPR _ver_minor "${_ver_minor} + 1")
    endif()
    # build 段固定 3 位零填充(001..999): 版本串/文件名字典序 = 数值序
    if(_ver_new_build LESS 10)
        set(_ver_build_3 "00${_ver_new_build}")
    elseif(_ver_new_build LESS 100)
        set(_ver_build_3 "0${_ver_new_build}")
    else()
        set(_ver_build_3 "${_ver_new_build}")
    endif()
    set(PDF_PLUGIN_VERSION "${_ver_major}.${_ver_minor}.${_ver_build_3}")
    file(WRITE "${PDF_VERSION_FILE}" "${PDF_PLUGIN_VERSION}\n")
    message(STATUS "Version: ${_ver_major}.${_ver_minor}.${_ver_build} -> ${PDF_PLUGIN_VERSION}")
else()
    set(PDF_PLUGIN_VERSION "0.2.001")
    message(WARNING "Cannot parse build/plugin_build_version.txt, using default ${PDF_PLUGIN_VERSION}")
endif()

# 版本注入源文件 (仅此文件受版本变化影响, 避免全量重编译)
set(PDF_PLUGIN_DESCRIPTION
    "v${PDF_PLUGIN_VERSION}")
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/src/pdf_version_gen.cpp.in"
    "${CMAKE_CURRENT_BINARY_DIR}/pdf_version_gen.cpp"
    @ONLY
)

# VS_VERSION_INFO FILEVERSION 格式 (major,minor,build,0) — DLL 文件属性版本
# rc.exe 按 C 常量解析数值字段: 前导零会被当八进制("001"=1), 须去零
string(REGEX MATCH "^([0-9]+)\\.([0-9]+)\\.([0-9]+)$" _rcv "${PDF_PLUGIN_VERSION}")
if(_rcv)
    set(_rc_a "${CMAKE_MATCH_1}")
    set(_rc_b "${CMAKE_MATCH_2}")
    set(_rc_c "${CMAKE_MATCH_3}")
    string(REGEX REPLACE "^0+([0-9])" "\\1" _rc_major "${_rc_a}")
    string(REGEX REPLACE "^0+([0-9])" "\\1" _rc_minor "${_rc_b}")
    string(REGEX REPLACE "^0+([0-9])" "\\1" _rc_build "${_rc_c}")
    set(PDF_VERSION_RC "${_rc_major},${_rc_minor},${_rc_build},0")
else()
    set(PDF_VERSION_RC "0,2,1,0")
endif()
configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/res/plugin_version.rc.in"
    "${CMAKE_CURRENT_BINARY_DIR}/plugin_version.rc"
    @ONLY
)

# 插件产物输出目录 (可 -DPLUGIN_OUT_DIR=... 覆盖)
# 默认=本仓库 build/plugins/: 测试时在 fcc 设置-扩展页 [添加本地扩展] 指向该目录
if(NOT PLUGIN_OUT_DIR)
    set(PLUGIN_OUT_DIR "${CMAKE_BINARY_DIR}/plugins" CACHE PATH "plugin output dir")
endif()

# PDFium 预编译包 (bblanchon/pdfium-binaries chromium/8179, BSD-3-Clause)
set(PDFIUM_DIR "${CMAKE_CURRENT_SOURCE_DIR}/3rd/pdfium")
if(NOT EXISTS "${PDFIUM_DIR}/include/fpdfview.h")
    message(FATAL_ERROR "PDFium 未就绪: ${PDFIUM_DIR}/include/fpdfview.h 不存在 (运行 3rd/fetch_pdfium.bat 下载)")
endif()

add_library(fcc_pdf_plugin SHARED
    src/pdf_plugin.cpp
    src/pdf_system_integration.cpp
    src/pdf_fcc_format.cpp
    src/pdf_vector_extract.cpp
    src/pdf_writeback.cpp
    src/pdf_edit_bridge.cpp
    src/pdf_pdfium_engine.cpp
    src/pdf_text_format.cpp
    src/pdf_text_extract.cpp
    src/pdf_text_writeback.cpp)
# CMake 生成的版本源文件与 DLL 版本资源 (见上方版本号自动递增段)
target_sources(fcc_pdf_plugin PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}/pdf_version_gen.cpp"
    "${CMAKE_CURRENT_BINARY_DIR}/plugin_version.rc")
target_include_directories(fcc_pdf_plugin PRIVATE api src "${PDFIUM_DIR}/include")
target_link_libraries(fcc_pdf_plugin PRIVATE "${PDFIUM_DIR}/lib/pdfium.dll.lib")

if(MSVC)
    target_compile_options(fcc_pdf_plugin PRIVATE /utf-8 /W1 /EHa)
    target_compile_definitions(fcc_pdf_plugin PRIVATE NOMINMAX)
    # 与主工程/预编译 pdfium.lib 一致使用 /MT
    set_target_properties(fcc_pdf_plugin PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()

set_target_properties(fcc_pdf_plugin PROPERTIES WINDOWS_EXPORT_ALL_SYMBOLS OFF)
# VS 多配置生成器默认给每配置加子目录, 逐配置钉死到 plugins 根 (与主工程插件一致)
set_target_properties(fcc_pdf_plugin PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY_DEBUG "${PLUGIN_OUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELEASE "${PLUGIN_OUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_RELWITHDEBINFO "${PLUGIN_OUT_DIR}"
    RUNTIME_OUTPUT_DIRECTORY_MINSIZEREL "${PLUGIN_OUT_DIR}"
    LIBRARY_OUTPUT_DIRECTORY_DEBUG "${PLUGIN_OUT_DIR}"
    LIBRARY_OUTPUT_DIRECTORY_RELEASE "${PLUGIN_OUT_DIR}"
    LIBRARY_OUTPUT_DIRECTORY_RELWITHDEBINFO "${PLUGIN_OUT_DIR}"
    LIBRARY_OUTPUT_DIRECTORY_MINSIZEREL "${PLUGIN_OUT_DIR}")

# 运行时依赖 pdfium.dll 复制到输出目录 (与插件 dll 同目录根级)
if(WIN32 AND EXISTS "${PDFIUM_DIR}/bin/pdfium.dll")
    add_custom_command(TARGET fcc_pdf_plugin POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory "${PLUGIN_OUT_DIR}"
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${PDFIUM_DIR}/bin/pdfium.dll" "${PLUGIN_OUT_DIR}/")
endif()

# Apache-2.0 许可证文本随发布物分发 (合规义务: 发布物须随附 PDFium 许可证)
if(EXISTS "${PDFIUM_DIR}/LICENSE")
    add_custom_command(TARGET fcc_pdf_plugin POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${PDFIUM_DIR}/LICENSE" "${PLUGIN_OUT_DIR}/LICENSE-pdfium.txt")
endif()

# ---- 单元测试目标: 默认不生成 (build.bat 默认只编译插件本体, 省掉各测试 exe
# 重复编译同一批 src 的开销; build.bat test / -DFCC_BUILD_TESTS=ON 时才生成) ----
option(FCC_BUILD_TESTS "Build standalone test executables (OFF = plugin only)" OFF)
if(NOT FCC_BUILD_TESTS)
    return()
endif()

# ---- 独立单元测试 (不依赖 fcc 宿主): stub HostApi 直接验证插件功能 ----
add_executable(fcc_pdf_test test/test_plugin_host.cpp)
target_include_directories(fcc_pdf_test PRIVATE api)
if(MSVC)
    target_compile_options(fcc_pdf_test PRIVATE /utf-8 /W1)
    set_target_properties(fcc_pdf_test PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()
# 依赖插件的运行时拷贝: 测试运行前确保 dll/pdfium.dll 可加载
add_dependencies(fcc_pdf_test fcc_pdf_plugin)

# ---- 矢量格式层单测(纯格式编解码, 零 PDFium/宿主依赖): 直接编译源文件 ----
add_executable(fcc_pdf_vecfmt_test test/test_pdf_vector.cpp src/pdf_fcc_format.cpp)
target_include_directories(fcc_pdf_vecfmt_test PRIVATE src)
if(MSVC)
    target_compile_options(fcc_pdf_vecfmt_test PRIVATE /utf-8 /W1)
    set_target_properties(fcc_pdf_vecfmt_test PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()

# ---- PDF→fcc 矢量转换测试(链 PDFium) ----
add_executable(fcc_pdf_extract_test test/test_pdf_vector_extract.cpp
    src/pdf_fcc_format.cpp src/pdf_vector_extract.cpp src/pdf_pdfium_engine.cpp
    src/pdf_text_format.cpp src/pdf_text_extract.cpp src/pdf_text_writeback.cpp)
target_include_directories(fcc_pdf_extract_test PRIVATE src "${PDFIUM_DIR}/include")
target_link_libraries(fcc_pdf_extract_test PRIVATE "${PDFIUM_DIR}/lib/pdfium.dll.lib")
if(MSVC)
    target_compile_options(fcc_pdf_extract_test PRIVATE /utf-8 /W1)
    set_target_properties(fcc_pdf_extract_test PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()
if(WIN32 AND EXISTS "${PDFIUM_DIR}/bin/pdfium.dll")
    add_custom_command(TARGET fcc_pdf_extract_test POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${PDFIUM_DIR}/bin/pdfium.dll" "$<TARGET_FILE_DIR:fcc_pdf_extract_test>")
endif()

# ---- fcc→PDF 写回测试(链 PDFium) ----
add_executable(fcc_pdf_writeback_test test/test_pdf_writeback.cpp
    src/pdf_fcc_format.cpp src/pdf_vector_extract.cpp src/pdf_pdfium_engine.cpp
    src/pdf_writeback.cpp
    src/pdf_text_format.cpp src/pdf_text_extract.cpp src/pdf_text_writeback.cpp)
target_include_directories(fcc_pdf_writeback_test PRIVATE src "${PDFIUM_DIR}/include")
target_link_libraries(fcc_pdf_writeback_test PRIVATE "${PDFIUM_DIR}/lib/pdfium.dll.lib")
if(MSVC)
    target_compile_options(fcc_pdf_writeback_test PRIVATE /utf-8 /W1)
    set_target_properties(fcc_pdf_writeback_test PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()
if(WIN32 AND EXISTS "${PDFIUM_DIR}/bin/pdfium.dll")
    add_custom_command(TARGET fcc_pdf_writeback_test POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${PDFIUM_DIR}/bin/pdfium.dll" "$<TARGET_FILE_DIR:fcc_pdf_writeback_test>")
endif()

# ---- v47 编辑桥集成测试(链 PDFium) ----
add_executable(fcc_pdf_bridge_test test/test_pdf_edit_bridge.cpp
    src/pdf_fcc_format.cpp src/pdf_vector_extract.cpp src/pdf_pdfium_engine.cpp
    src/pdf_writeback.cpp
    src/pdf_edit_bridge.cpp
    src/pdf_text_format.cpp src/pdf_text_extract.cpp src/pdf_text_writeback.cpp)
target_include_directories(fcc_pdf_bridge_test PRIVATE src "${PDFIUM_DIR}/include")
target_link_libraries(fcc_pdf_bridge_test PRIVATE "${PDFIUM_DIR}/lib/pdfium.dll.lib")
if(MSVC)
    target_compile_options(fcc_pdf_bridge_test PRIVATE /utf-8 /W1)
    set_target_properties(fcc_pdf_bridge_test PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()
if(WIN32 AND EXISTS "${PDFIUM_DIR}/bin/pdfium.dll")
    add_custom_command(TARGET fcc_pdf_bridge_test POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${PDFIUM_DIR}/bin/pdfium.dll" "$<TARGET_FILE_DIR:fcc_pdf_bridge_test>")
endif()

# ---- (#2944图像层) 页内图像对象独立像素层测试(链 PDFium) ----
add_executable(fcc_pdf_image_test test/test_pdf_image_extract.cpp
    src/pdf_fcc_format.cpp src/pdf_vector_extract.cpp src/pdf_pdfium_engine.cpp
    src/pdf_writeback.cpp
    src/pdf_text_format.cpp src/pdf_text_extract.cpp src/pdf_text_writeback.cpp)
target_include_directories(fcc_pdf_image_test PRIVATE src "${PDFIUM_DIR}/include")
target_link_libraries(fcc_pdf_image_test PRIVATE "${PDFIUM_DIR}/lib/pdfium.dll.lib")
if(MSVC)
    target_compile_options(fcc_pdf_image_test PRIVATE /utf-8 /W1)
    set_target_properties(fcc_pdf_image_test PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()
if(WIN32 AND EXISTS "${PDFIUM_DIR}/bin/pdfium.dll")
    add_custom_command(TARGET fcc_pdf_image_test POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${PDFIUM_DIR}/bin/pdfium.dll" "$<TARGET_FILE_DIR:fcc_pdf_image_test>")
endif()

# ---- (#2944) pdfium RemoveObject→reinsert z 序重排能力测试(链 PDFium) ----
add_executable(fcc_pdf_zorder_test test/test_pdf_zorder.cpp
    src/pdf_fcc_format.cpp src/pdf_vector_extract.cpp src/pdf_pdfium_engine.cpp
    src/pdf_text_format.cpp src/pdf_text_extract.cpp)
target_include_directories(fcc_pdf_zorder_test PRIVATE src "${PDFIUM_DIR}/include")
target_link_libraries(fcc_pdf_zorder_test PRIVATE "${PDFIUM_DIR}/lib/pdfium.dll.lib")
if(MSVC)
    target_compile_options(fcc_pdf_zorder_test PRIVATE /utf-8 /W1)
    set_target_properties(fcc_pdf_zorder_test PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()
if(WIN32 AND EXISTS "${PDFIUM_DIR}/bin/pdfium.dll")
    add_custom_command(TARGET fcc_pdf_zorder_test POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${PDFIUM_DIR}/bin/pdfium.dll" "$<TARGET_FILE_DIR:fcc_pdf_zorder_test>")
endif()

# ---- (#2971) PDFium 跨文档并发压力+文档复用+免重复渲染断言+性能数字 ----
# 覆盖: ①多线程并行渲染 vs 串行结果 hash 逐位一致 ②长跑无崩溃 ③engine
# doc/bytes 池复用断言(docParses==1) ④磁盘幂等缓存命中零重渲断言
# ⑤串行 vs 并行 8 层 stratum 总耗时(性能数字)
add_executable(fcc_pdf_parallel_test test/test_pdf_parallel.cpp
    src/pdf_fcc_format.cpp src/pdf_vector_extract.cpp src/pdf_pdfium_engine.cpp
    src/pdf_writeback.cpp src/pdf_edit_bridge.cpp
    src/pdf_text_format.cpp src/pdf_text_extract.cpp src/pdf_text_writeback.cpp)
target_include_directories(fcc_pdf_parallel_test PRIVATE src "${PDFIUM_DIR}/include")
target_link_libraries(fcc_pdf_parallel_test PRIVATE "${PDFIUM_DIR}/lib/pdfium.dll.lib")
if(MSVC)
    target_compile_options(fcc_pdf_parallel_test PRIVATE /utf-8 /W1)
    set_target_properties(fcc_pdf_parallel_test PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()
if(WIN32 AND EXISTS "${PDFIUM_DIR}/bin/pdfium.dll")
    add_custom_command(TARGET fcc_pdf_parallel_test POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${PDFIUM_DIR}/bin/pdfium.dll" "$<TARGET_FILE_DIR:fcc_pdf_parallel_test>")
endif()
