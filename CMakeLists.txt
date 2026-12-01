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
    src/pdf_text_format.cpp
    src/pdf_text_extract.cpp
    src/pdf_text_writeback.cpp)
target_include_directories(fcc_pdf_plugin PRIVATE api "${PDFIUM_DIR}/include")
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

# ---- 独立单元测试 (不依赖 fcc 宿主): stub HostApi 直接验证插件功能 ----
option(FCC_BUILD_TEST "Build fcc_pdf_test standalone plugin test" ON)
if(FCC_BUILD_TEST)
    add_executable(fcc_pdf_test test/test_plugin_host.cpp)
    target_include_directories(fcc_pdf_test PRIVATE api)
    if(MSVC)
        target_compile_options(fcc_pdf_test PRIVATE /utf-8 /W1)
        set_target_properties(fcc_pdf_test PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
    endif()
    # 依赖插件的运行时拷贝: 测试运行前确保 dll/pdfium.dll 可加载
    add_dependencies(fcc_pdf_test fcc_pdf_plugin)
endif()

# ---- 矢量格式层单测(纯格式编解码, 零 PDFium/宿主依赖): 直接编译源文件 ----
add_executable(fcc_pdf_vecfmt_test test/test_pdf_vector.cpp src/pdf_fcc_format.cpp)
target_include_directories(fcc_pdf_vecfmt_test PRIVATE src)
if(MSVC)
    target_compile_options(fcc_pdf_vecfmt_test PRIVATE /utf-8 /W1)
    set_target_properties(fcc_pdf_vecfmt_test PROPERTIES MSVC_RUNTIME_LIBRARY "MultiThreaded")
endif()

# ---- PDF→fcc 矢量转换测试(链 PDFium) ----
add_executable(fcc_pdf_extract_test test/test_pdf_vector_extract.cpp
    src/pdf_fcc_format.cpp src/pdf_vector_extract.cpp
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
    src/pdf_fcc_format.cpp src/pdf_vector_extract.cpp src/pdf_writeback.cpp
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
    src/pdf_fcc_format.cpp src/pdf_vector_extract.cpp src/pdf_writeback.cpp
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
    src/pdf_fcc_format.cpp src/pdf_vector_extract.cpp src/pdf_writeback.cpp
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
    src/pdf_fcc_format.cpp src/pdf_vector_extract.cpp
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
