// ============================================================================
// fcc Plugin API v44 - Standard Third-Party Plugin Interface
//
// Design principles:
// 1. Pure DLL - no headers needed by plugin developers
// 2. Plugin exports ONE function: fcc_plugin_get_api() returning a struct
// 3. Host provides an FccHostApi struct to the plugin for callbacks
// 4. ABI stable via explicit C interface + version field
// 5. FccHostApi 仅做尾部追加(append-only), FCC_PLUGIN_API_VERSION
//    = 当前布局版本(结构体尾部追加序号最大值, 与下方 vN 历史标记一致):
//      - 插件编译时的头版本决定其可见的 FccHostApi 字段范围;
//      - 旧插件(小 version)只读前段字段, 在新 host 上天然兼容;
//      - 插件在 init 里应检查 host->version >= 需要的 vN 再调用该 vN 函数;
//      - host 拒绝 version > FCC_PLUGIN_API_VERSION 的插件(其可能读越界)。
//   v37 例外: v32~v36 的 python_* 4字段已删除(python plugin 移除), 中段
//   布局变化 → MIN 同步提到 37, 拒绝一切旧布局插件(字段错位=崩溃)。
//   v47: FccFileFormatPluginFuncs 尾部追加 make_edit_project/
//   save_back_to_source(通用编辑提供者协议, 宿主侧按 version>=47 判空;
//   结构体拷贝按版本截断防旧插件越界读)。
//   v48: FccHostApi 尾部追加 register_system_association(插件格式系统
//   默认关联声明: 主体走勾选同链设 UserChoice+Hash, 「自动」开关与用户
//   意愿门控内聚在主体侧, 任何插件格式通用, 主体零格式知识)。
//
// Plugin lifecycle:
//   1. Host LoadLibrary(plugin.dll)
//   2. Host calls fcc_plugin_get_api() -> gets FccPluginApi struct
//   3. Host calls api->init(hostApi) -> plugin receives host callbacks
//   4. Host calls api->update() each frame (optional)
//   5. Host calls api->shutdown() on unload
//
// Plugin categories (set via api->category field after init):
//   video, image_processing, ui, input, softbody, renderer,
//   script, file_format, audio, physics, custom
// ============================================================================

// ============================================================================

#pragma once
#include <stdint.h>
#include <stdbool.h>

// v39: 全屏上采样/抗锯齿回调 (#2100 DLSS插件) — Present 路径
// sceneTex→backbuffer, 优先于内置 FXAA。渲染线程同步调用。
typedef bool (*FccUpscaleFn)(void* device, void* context,
                             void* srcTex, void* dstTex,
                             int sw, int sh, int dw, int dh,
                             bool reset);

#ifdef __cplusplus
extern "C" {
#endif

// Keybind input types (for keybind_register_binding)
#define FCC_INPUT_KEYBOARD  0
#define FCC_INPUT_MOUSE     1
#define FCC_INPUT_WHEEL     2

// Keybind modifier flags (for keybind_register_binding)
#define FCC_MOD_CTRL   1
#define FCC_MOD_SHIFT  2
#define FCC_MOD_ALT    4

// Common GLFW key codes (for keybind_register_binding inputType=FCC_INPUT_KEYBOARD)
// These match GLFW3 key codes, allowing plugins to reference them without GLFW headers
#define FCC_KEY_SPACE      32
#define FCC_KEY_APOSTROPHE 39
#define FCC_KEY_COMMA      44
#define FCC_KEY_MINUS      45
#define FCC_KEY_PERIOD     46
#define FCC_KEY_SLASH      47
#define FCC_KEY_0   48
#define FCC_KEY_1   49
#define FCC_KEY_2   50
#define FCC_KEY_3   51
#define FCC_KEY_4   52
#define FCC_KEY_5   53
#define FCC_KEY_6   54
#define FCC_KEY_7   55
#define FCC_KEY_8   56
#define FCC_KEY_9   57
#define FCC_KEY_SEMICOLON  59
#define FCC_KEY_EQUAL      61
#define FCC_KEY_A   65
#define FCC_KEY_B   66
#define FCC_KEY_C   67
#define FCC_KEY_D   68
#define FCC_KEY_E   69
#define FCC_KEY_F   70
#define FCC_KEY_G   71
#define FCC_KEY_H   72
#define FCC_KEY_I   73
#define FCC_KEY_J   74
#define FCC_KEY_K   75
#define FCC_KEY_L   76
#define FCC_KEY_M   77
#define FCC_KEY_N   78
#define FCC_KEY_O   79
#define FCC_KEY_P   80
#define FCC_KEY_Q   81
#define FCC_KEY_R   82
#define FCC_KEY_S   83
#define FCC_KEY_T   84
#define FCC_KEY_U   85
#define FCC_KEY_V   86
#define FCC_KEY_W   87
#define FCC_KEY_X   88
#define FCC_KEY_Y   89
#define FCC_KEY_Z   90
#define FCC_KEY_LEFT_BRACKET  91
#define FCC_KEY_BACKSLASH     92
#define FCC_KEY_RIGHT_BRACKET 93
#define FCC_KEY_GRAVE_ACCENT  96
#define FCC_KEY_ESCAPE   256
#define FCC_KEY_ENTER    257
#define FCC_KEY_TAB      258
#define FCC_KEY_BACKSPACE 259
#define FCC_KEY_INSERT   260
#define FCC_KEY_DELETE   261
#define FCC_KEY_RIGHT    262
#define FCC_KEY_LEFT     263
#define FCC_KEY_DOWN     264
#define FCC_KEY_UP       265
#define FCC_KEY_F1   290
#define FCC_KEY_F2   291
#define FCC_KEY_F3   292
#define FCC_KEY_F4   293
#define FCC_KEY_F5   294
#define FCC_KEY_F6   295
#define FCC_KEY_F7   296
#define FCC_KEY_F8   297
#define FCC_KEY_F9   298
#define FCC_KEY_F10  299
#define FCC_KEY_F11  300
#define FCC_KEY_F12  301

// (#2933) 宿主导航事件(经 input_register 回调广播): key=导航意图
// (+1/-1=next/prev_image, +2/-2=page down/up, +3/-3=last/first_image)。
// 宿主在图片导航意图层(showImageSkipSmall/Page/First/Last)执行前广播;
// 插件返回 true=已接管(如多页文档在文档内翻页), 宿主跳过目录切换;
// 返回 false=宿主继续原有导航。主线程同步(回调内勿再调用宿主导航)。
#define FCC_EVENT_NAVIGATE 102

// ============================================================================
// API Version
// ============================================================================
// = FccHostApi 当前布局版本(下方尾部追加的 vN 历史标记最大值)。
// host 拒绝 version > 本值的插件; v37 起中段 python_* 字段已删除 → 布局
// 与 v4~v36 全部不兼容, MIN=37 拒绝旧布局插件(仅同版本布局可加载)。
#define FCC_PLUGIN_API_VERSION 48
// host 接受的插件最低版本(v37: python_* 字段删除=中段布局变化, 旧版插件
// 按旧偏移读字段必然错位 → 拒绝加载并日志提示更新插件)
#define FCC_PLUGIN_API_VERSION_MIN 37

// Plugin categories
typedef enum {
    FCC_CAT_UNKNOWN      = 0,
    FCC_CAT_VIDEO        = 1,   // Video playback (like mpv)
    FCC_CAT_IMAGE_PROC   = 2,   // Image processing (like OpenCV/SR)
    FCC_CAT_UI           = 3,   // UI elements (menus, panels, overlays)
    FCC_CAT_INPUT        = 4,   // Input handling (keyboard/mouse hooks)
    FCC_CAT_SOFTBODY     = 5,   // Soft body physics
    FCC_CAT_RENDERER     = 6,   // Custom rendering hooks
    FCC_CAT_SCRIPT       = 7,   // Script bridge (lua; v37前为python, 数值不变)
    FCC_CAT_FILE_FORMAT  = 8,   // File format decoder/encoder (images, docs, archives, etc.)
    FCC_CAT_AUDIO        = 9,   // Audio playback/processing
    FCC_CAT_PHYSICS      = 10,  // Full physics system takeover
    FCC_CAT_CUSTOM       = 99,  // Custom functionality
} FccPluginCategory;

// ============================================================================
// Host API — callbacks the plugin can call to control fcc
// ============================================================================
typedef struct FccHostApi {
    uint32_t version;

    // ---- Config access ----
    // Get config value as string/float/int/bool by key name
    const char* (*config_get_string)(const char* key);
    float       (*config_get_float)(const char* key);
    int         (*config_get_int)(const char* key);
    bool        (*config_get_bool)(const char* key);
    // Set config value at runtime (hot reload)
    void        (*config_set_float)(const char* key, float val);
    // Set config float at runtime WITHOUT any persistence (no disk IO)
    // Used for auto-defaults that shouldn't trigger per-image or global saves
    void        (*config_set_float_runtime)(const char* key, float val);
    void        (*config_set_int)(const char* key, int val);
    void        (*config_set_bool)(const char* key, bool val);

    // ---- Viewer / Display state ----
    float (*viewer_get_scale)();
    void  (*viewer_set_scale)(float s);
    void  (*viewer_set_scale_direct)(float s); // 直接设置scale不走动画
    float (*viewer_get_offset_x)();
    float (*viewer_get_offset_y)();
    void  (*viewer_set_offset)(float x, float y);
    int   (*viewer_get_rotation)();
    void  (*viewer_set_rotation)(int rot);
    void  (*viewer_get_screen_size)(int* w, int* h);
    void  (*viewer_get_image_size)(int* w, int* h);
    const char* (*viewer_get_current_source)();
    void  (*viewer_navigate)(int delta);  // +1 next, -1 prev

    // ---- Music display size control ----
    // Get/set the base display size (baseW, baseH) for music cover display.
    // Used by plugin to toggle between fullscreen and default music_cover_width.
    void  (*viewer_get_base_size)(float* w, float* h);
    void  (*viewer_set_base_size)(float w, float h);
    // Get/set music fullscreen state (independent from videoFullscreen).
    bool  (*viewer_get_music_fullscreen)();
    void  (*viewer_set_music_fullscreen)(bool fullscreen);
    // Check if current mode is music
    bool  (*viewer_get_is_music)();

    // ---- Texture access ----
    // Returns current texture pixel data (RGBA, CPU-side)
    // Caller must NOT free; valid until next frame.
    const uint8_t* (*get_texture_pixels)(int* w, int* h);
    // Upload pixels as texture, returns texture id
    unsigned int   (*upload_texture)(const uint8_t* rgba, int w, int h);
    void           (*free_texture)(unsigned int id);

    // ---- Rendering hooks ----
    // Get current FBO for rendering
    unsigned int (*get_render_fbo)();
    // Get FBO dimensions
    void (*get_fbo_size)(int* w, int* h);

    // ---- Video control (if video plugin exists) ----
    void (*video_play)(const char* path);
    void (*video_pause)();
    void (*video_resume)();
    void (*video_seek)(double seconds);
    double (*video_position)();
    double (*video_duration)();
    void (*video_set_volume)(int vol);

    // ---- Soft body control ----
    void (*softbody_poke)(float x, float y, float strength);
    void (*softbody_reset)();
    void (*softbody_set_enabled)(bool enabled);

    // ---- UI hooks ----
    // Register a menu item shown in right-click context menu
    void (*ui_register_menu)(const char* label, void (*callback)(void*), void* userdata);
    // Set menu item placement: show after this built-in label (e.g. "视频截帧")
    void (*ui_set_menu_after)(const char* label, const char* afterLabel);
    // Set menu item conditional visibility callback (return false to hide)
    void (*ui_set_menu_visible)(const char* label, bool (*callback)(void*), void* userdata);
    // Show a toast message
    void (*ui_show_toast)(const char* text);
    // Register ImGui draw callback (called every frame during UI pass)
    void (*ui_register_draw)(void (*callback)(void*), void* userdata);

    // ---- Input hooks ----
    // Register keyboard/mouse event callback
    // callback receives: event_type, key, x, y, modifiers
    // event_type: 0=key_down, 1=key_up, 2=mouse_move, 3=mouse_down, 4=mouse_up, 5=wheel,
    //             102=FCC_EVENT_NAVIGATE(宿主导航事件, 见顶部宏; 返回true=接管)
    void (*input_register)(bool (*callback)(int event_type, int key, int x, int y, int modifiers, void*), void* userdata);
    // Simulate input (inject events)
    void (*input_inject_key)(int key, bool down);
    void (*input_inject_mouse)(int x, int y, int button, bool down);
    void (*input_inject_wheel)(int delta);

    // ---- Logging ----
    void (*log)(const char* fmt, ...);

    // ---- Window control ----
    void (*window_set_always_on_top)(bool on_top);
    void (*window_set_opacity)(float alpha);
    void (*window_invalidate)();  // Force redraw

    // ---- High-level UI drawing (v2 additions) ----
    // These allow plugins to draw simple UI without linking ImGui.
    // Must be called inside a ui_register_draw callback.
    // Window flags bitmask: 1=NoResize, 2=NoCollapse, 4=NoMove, 8=AlwaysAutoResize
    bool  (*ui_begin)(const char* title, float x, float y, float w, float h, int flags);
    void  (*ui_end)();
    void  (*ui_text)(const char* text);
    void  (*ui_text_colored)(float r, float g, float b, float a, const char* text);
    bool  (*ui_button)(const char* label);
    void  (*ui_separator)();
    void  (*ui_progress)(float fraction);  // 0.0 ~ 1.0
    bool  (*ui_checkbox)(const char* label, bool* v);
    bool  (*ui_slider_float)(const char* label, float* v, float min, float max);
    bool  (*ui_slider_int)(const char* label, int* v, int min, int max);
    double (*ui_get_time)();  // high-precision time (seconds)
    // Plot a line graph (like ImGui::PlotLines)
    // label: plot title, values: float array, values_count: number of points
    // values_offset: ring buffer offset, overlay_text: text shown on top
    void (*ui_plot_lines)(const char* label, const float* values, int values_count,
                          float scale_min, float scale_max,
                          const char* overlay_text, int values_offset);
    void (*ui_same_line)();
    void (*ui_get_window_pos)(float* x, float* y);
    void (*ui_get_window_size)(float* w, float* h);
    void (*ui_set_window_pos)(float x, float y);
    bool (*ui_is_window_hovered)();
    // Display a texture (from upload_texture) as an image in the ImGui UI
    void (*ui_image)(unsigned int texture_id, float w, float h);
    // ImageButton: returns true if clicked
    bool (*ui_image_button)(const char* label, unsigned int texture_id, float w, float h);

    // ---- v3 additions: plugin interop ----
    // Find another plugin's function table by category.
    const void* (*find_plugin_funcs)(int category);
    const char* (*get_plugin_name)(int category);
    // Get current image's original pixels (from decode cache, NOT FBO)
    const uint8_t* (*get_original_pixels)(int* w, int* h);
    // Set process busy state (prevents single-instance kill, enables background join on exit)
    // name: identifier string, enables: true=busy/false=idle
    void (*set_busy_state)(const char* name, bool enabled);

    // ---- v4 additions ----

    // ---- Command line access ----
    // Get number of command line arguments (including program path)
    int  (*get_argc)();
    // Get specific command line argument (index 0 = exe path), NULL if out of range
    const char* (*get_argv)(int index);
    // Check if a specific flag/option was passed (--flag or --flag=value)
    bool (*has_arg)(const char* name);
    // Get value for a --key=value style argument, NULL if not present
    const char* (*get_arg_value)(const char* key);

    // ---- File format registration ----
    // Register a file extension as supported by this plugin
    // ext: ".heic", ".avif", ".jxl" (with dot, case insensitive)
    // category: 0=image, 1=video, 2=audio, 3=document/archive
    // Returns true on success
    bool (*register_format)(const char* ext, int category);
    // Query all registered formats (returns count, fills buffer)
    int  (*get_registered_formats)(char* outBuf, int bufSize);
    // Check if a file extension is supported by any loaded plugin
    bool (*is_format_supported)(const char* ext);

    // ---- Video control panel access ----
    // Show/hide the video control panel
    void (*video_panel_show)(bool show);
    // Check if video control panel is currently visible
    bool (*video_panel_is_visible)();
    // Get video panel rectangle (x, y, w, h on screen)
    void (*video_panel_get_rect)(float* x, float* y, float* w, float* h);
    // Get current image display rectangle (x, y, w, h on screen)
    void (*image_get_rect)(float* x, float* y, float* w, float* h);
    // Set video player properties: speed, volume, loop, pause state
    void (*video_set_speed)(double speed);
    double (*video_get_speed)();
    void (*video_set_loop)(bool loop);
    bool (*video_get_loop)();
    void (*video_set_paused)(bool paused);
    bool (*video_is_paused)();
    // Frame step (forward=true: next frame, false: previous frame)
    void (*video_frame_step)(bool forward);
    // Get video frame dimensions
    void (*video_get_frame_size)(int* w, int* h);
    // Get/set audio tracks
    int  (*video_track_count)();
    bool (*video_track_info)(int idx, char* type, int type_sz, int* id,
                             char* title, int title_sz, char* lang, int lang_sz, bool* selected);
    void (*video_set_sid)(int id);
    int  (*video_get_sid)();
    void (*video_set_aid)(int id);
    int  (*video_get_aid)();
    // Get all tracks as JSON string (caller must NOT free)
    const char* (*video_tracks_json)();

    // ---- Display content control ----
    // Replace the current display texture with custom RGBA pixels
    // This overrides the normal image display until clear_display_override is called
    bool (*set_display_override)(const uint8_t* rgba, int w, int h);
    // Clear display override, return to normal image display
    void (*clear_display_override)();
    // Check if display is currently overridden by a plugin
    bool (*is_display_overridden)();
    // Invalidate current video texture (forces re-render on next frame)
    // Used by music cover browser when switching back to default cover
    void (*invalidate_video_texture)();
    // Get DX11 texture handle for direct GPU texture manipulation
    // Returns a handle that can be used with the renderer's texture system
    unsigned int (*create_dx11_texture)(const uint8_t* rgba, int w, int h);
    void (*destroy_texture)(unsigned int handle);
    // Set the active display texture (from create_dx11_texture)
    void (*set_display_texture)(unsigned int handle, int w, int h);
    // Get current DX11 device and context (for advanced GPU operations)
    // Returns void* pointers to ID3D11Device* and ID3D11DeviceContext*
    void (*get_dx11_device)(void** device, void** context);
    uint64_t (*dx11_copy_issued)();
    uint64_t (*dx11_copy_completed)();

    // ---- Physics system access ----
    // Enable/disable physics
    void (*physics_set_enabled)(bool enabled);
    bool (*physics_is_enabled)();
    // Get physics parameters (mass, gravity, damping, stiffness, springK)
    void (*physics_get_params)(float* gravity, float* mass, float* damping,
                               float* stiffness, float* springK);
    // Set physics parameters at runtime
    void (*physics_set_params)(float gravity, float mass, float damping,
                               float stiffness, float springK);
    // Get physics mesh info
    int  (*physics_get_mesh_divisions)();
    int  (*physics_get_particle_count)();
    // Get particle positions (physical coordinates, meters)
    // Returns pointer to array of [x,y] pairs, count = physics_get_particle_count()
    const float* (*physics_get_positions)();
    const float* (*physics_get_velocities)();
    // Apply force/impulse to a particle by index
    void (*physics_apply_force)(int particleIdx, float fx, float fy);
    void (*physics_apply_impulse)(int particleIdx, float ix, float iy);
    // Poke the physics surface at normalized UV coordinates
    void (*physics_poke)(float u, float v, float strength);
    // Reset physics to rest state
    void (*physics_reset)();
    // Set wind parameters
    void (*physics_set_wind)(bool enabled, float force, float direction, float duration);
    // Get max displacement (for detecting activity)
    float (*physics_max_displacement)();
    // Direct wind override (for plugin audio-driven wind system)
    // When active=true, bypasses normal wind timing logic and uses forceX/forceY directly
    // When active=false, restores normal wind behavior
    // wavelength/frequency: ripple params (<=0 means use global wind defaults)
    void (*physics_set_direct_wind)(bool active, float forceX, float forceY,
                                    float wavelength, float frequency);
    // Force-enable full-image cloth even when clothEnabled=false
    // For plugin use (airwave background perturbation needs cloth active)
    // When override=true: cloth is activated regardless of config
    // When override=false: restores original config-driven behavior
    void (*physics_set_cloth_override)(bool override_enabled);
    // Force-disable cloth (freeze all non-curve particles)
    // When disabled=true: cloth particles become rigid regardless of config
    // Used by airwave system when idleMult=0 (curves exist, no full-image cloth needed)
    void (*physics_set_cloth_force_disable)(bool disabled);
    // Set cloth-only wind (plugin airwave system): independent from direct_wind
    // forceX/Y: wind force vector for cloth particles ONLY (aero direction)
    // Curve/softbody particles are NOT affected by this wind
    void (*physics_set_cloth_wind)(bool active, float forceX, float forceY);
    // Check if the current image has user-drawn softbody curves (wireframes)
    // Returns true if curves exist (curve-based softbody), false if no curves (cloth-only)
    bool (*physics_has_curves)();
    // Check if the current image has per-image persisted airwave settings
    // Returns true if airwaveActive is set in imagePhysics for the current image
    bool (*physics_has_airwave_settings)();
    // ---- File operations ----
    // Open a file dialog for saving (returns selected path or NULL)
    const char* (*file_save_dialog)(const char* filter, const char* defaultName);
    // Open a file dialog for opening (returns selected path or NULL)
    const char* (*file_open_dialog)(const char* filter);
    // Get the current image's file path
    const char* (*get_current_file_path)();
    // Navigate to next/previous file (relative)
    void (*navigate_file)(int delta);
    // Navigate to absolute file index
    void (*navigate_to)(int idx);
    // Get total file count and current index
    int  (*get_file_count)();
    int  (*get_current_file_index)();

    // ---- Clipboard ----
    // Copy RGBA pixels to clipboard (as DIB)
    bool (*clipboard_copy_image)(const uint8_t* rgba, int w, int h);
    // Copy text to clipboard
    void (*clipboard_copy_text)(const char* text);
    // Get clipboard text (returns NULL if not text)
    const char* (*clipboard_get_text)();

    // ---- System info ----
    // Get fcc version string (e.g. "1.2.12")
    const char* (*get_fcc_version)();
    // Get exe directory path
    const char* (*get_exe_dir)();
    // Get config directory path (where fcc.json is)
    const char* (*get_config_dir)();

    // ---- Embedded resources ----
    // Get embedded resource data by name (e.g., "fcc.jpg" → returns JPEG file bytes)
    // Returns pointer to data (NOT to be freed by caller), sets *out_size.
    // Returns NULL if resource not found.
    const uint8_t* (*get_embedded_resource)(const char* name, int* out_size);

    // ---- v5: Keybind registration ----
    // Register a custom keybind action from a plugin.
    // action_id: unique identifier (e.g. "music_next_cover")
    // label: display name shown in keybind settings (will be i18n'd if translation exists)
    // category: display category for grouping in settings (e.g. "音乐封面")
    // callback: called when the action is triggered via keybind
    // userdata: passed to callback
    void (*keybind_register_action)(const char* action_id, const char* label,
                                    const char* category,
                                    void (*callback)(const char* action_id, void*),
                                    void* userdata);
    // Register a default binding for a previously registered action.
    // inputType: 0=keyboard, 1=mouse, 2=wheel
    // key: for keyboard = GLFW key code, for mouse = button (0=L,1=R,2=M), for wheel: 1=up, -1=down
    // mods: bitmask: 1=Ctrl, 2=Shift, 4=Alt
    // display: human-readable shortcut string (e.g. "Ctrl+Shift+→")
    void (*keybind_register_binding)(const char* action_id, int inputType,
                                     int key, int mods, const char* display);

    // ---- v5: Music cover overlay sync ----
    // Called by plugin after cover navigation to request host to sync overlay key + redraw.
    void (*sync_music_overlay)();

    // ---- v5: Music cover label persistence ----
    // Get the saved cover label for a music file (from .fcc.json).
    // Returns true if a saved label was found, fills buf. Returns false if no saved label.
    bool (*get_music_cover_label)(const char* musicPath, char* buf, int bufSize);
    // Set the current cover label for a music file (saved to .fcc.json).
    void (*set_music_cover_label)(const char* musicPath, const char* label);

    // ---- v6: Console output ----
    // Write raw bytes to the console (cmd.exe). Same mechanism as fcc --help output.
    // Uses the host's static CRT fd table which is already fixed via _dup2.
    // Returns number of bytes written, or -1 on error (no console attached).
    int (*console_write)(const char* data, int len);

    // ---- v7: Advanced UI helpers ----
    // Get remaining available content region size in the current window
    void (*ui_get_content_region_avail)(float* w, float* h);
    // Plot lines with explicit height (0=use default height)
    void (*ui_plot_lines_sized)(const char* label, const float* values, int values_count,
                                float scale_min, float scale_max,
                                const char* overlay_text, int values_offset,
                                float height);
    // Set current window size (for dynamic resizing, e.g. follow image height)
    void (*ui_set_window_size)(float w, float h);

    // ---- v8: Screen-space drawing API ----
    // These functions allow plugins to draw directly onto the screen using the
    // ImGui background draw list. They MUST be called within a ui_register_draw
    // callback (i.e. on the render thread, inside the ImGui frame).
    //
    // Colors are 0.0-1.0 floats (r,g,b,a).

    // Draw text at screen coordinates with given font size.
    // font_family: nullptr=default, or font family name from config (e.g. "Microsoft YaHei")
    void (*draw_text_screen)(const char* font_family, float x, float y, float size,
                             float r, float g, float b, float a, const char* text);
    // Draw text with outline shadow at screen coordinates.
    // radius: shadow offset radius in pixels (e.g. 2.0 = draw shadow text at ±2px in 8 directions)
    void (*draw_text_shadowed)(const char* font_family, float x, float y, float size,
                               float r, float g, float b, float a,
                               float sr, float sg, float sb, float sa,
                               float radius, const char* text);
    // Draw filled rectangle at screen coordinates (semi-transparent background, etc.)
    void (*draw_rect_screen)(float x, float y, float w, float h,
                             float r, float g, float b, float a);
    // Calculate text width in pixels at given font size (approximate, for layout)
    float (*calc_text_width)(const char* text, float size);
    // Get current image/music cover display rectangle (screen coordinates)
    void (*image_get_rect_lua)(float* x, float* y, float* w, float* h);

    // ---- v9: Image browser API ----
    // These functions allow plugins to implement a full image browser in script.

    // Decode an arbitrary image file to RGBA pixels.
    // path: UTF-8 file path
    // maxDim: maximum dimension (0 = no limit, downsample large images)
    // outBuf: receives pointer to RGBA pixel data (caller must NOT free, valid until next call)
    // Returns true on success, fills *outW, *outH.
    bool (*decode_image_file)(const char* path, int maxDim,
                              uint8_t** outBuf, int* outW, int* outH);
    // Free pixels returned by decode_image_file (optional, data is overwritten on next call)
    void (*free_decoded_pixels)(uint8_t* buf);
    // Encode RGBA pixels to an image file (PNG/JPEG/BMP/TGA).
    // path: output file path (extension determines format)
    // rgba: pixel data, w*h*4 bytes
    // format: "png", "jpeg", "bmp", "tga"
    // quality: JPEG quality 1-100 (ignored for others, 0=default)
    // Returns true on success.
    bool (*save_image_file)(const char* path, const uint8_t* rgba, int w, int h,
                            const char* format, int quality);
    // List files in a directory.
    // dir: UTF-8 directory path
    // pattern: file extension filter (e.g. "*.jpg;*.png"), or "*" for all
    // outBuf: receives JSON array of file info: [{"name":"file.jpg","size":12345,"isDir":false},...]
    // outBufSize: size of outBuf, returns -1 if too small
    // Returns number of entries, or -1 on error.
    int (*list_files)(const char* dir, const char* pattern,
                      char* outBuf, int outBufSize);
    // Get the file path at a specific index in the current image list.
    // Returns NULL if index out of range. Caller must NOT free.
    const char* (*get_file_path_at)(int index);

    // ---- v9: File system operations ----
    // Get file size in bytes (-1 on error)
    int64_t (*get_file_size)(const char* path);
    // Get file last-modified time (Unix timestamp, -1 on error)
    int64_t (*get_file_modified)(const char* path);
    // Copy a file. Returns true on success.
    bool (*copy_file)(const char* src, const char* dst);
    // Move/rename a file. Returns true on success.
    bool (*move_file)(const char* src, const char* dst);
    // Delete a file. Returns true on success.
    bool (*delete_file)(const char* path);
    // Create a directory. Returns true on success (or already exists).
    bool (*create_dir)(const char* path);

    // ---- v10: Async thumbnail pipeline ----
    // Request background decoding of a thumbnail (independent from main preloader cache).
    // maxDim: max thumbnail dimension in pixels (e.g. 128)
    // Thread-safe, non-blocking.
    void (*request_thumbnail)(const char* path, int maxDim);
    // Check if a thumbnail is decoded and upload to GPU texture.
    // Returns texId (>0) and fills outW/outH if ready, 0 if not ready.
    // outOrigW/outOrigH receive the original image dimensions (before downsampling).
    // outDurationSec (nullable): media duration in seconds for music/video thumbs; <0 if unknown.
    // Must be called on render thread.
    unsigned int (*poll_thumbnail)(const char* path, int* outW, int* outH,
                                    int* outOrigW, int* outOrigH,
                                    double* outDurationSec);
    // Free a thumbnail texture created by poll_thumbnail.
    void (*free_thumbnail)(unsigned int texId);

    // ---- v11: ImGui layout API ----
    // Begin a scrollable child region (for thumbnail grid scrolling)
    bool (*ui_begin_child)(const char* id, float w, float h, int border);
    void (*ui_end_child)();
    // Push/pop style colors (ImGuiCol_XXX enum values)
    void (*ui_push_style_color)(int target, float r, float g, float b, float a);
    void (*ui_pop_style_color)(int n);
    // Cursor position control
    void (*ui_set_cursor_pos)(float x, float y);
    void (*ui_get_cursor_pos)(float* x, float* y);
    // Get text size for layout calculations
    void (*ui_calc_text_size)(const char* text, float* outW, float* outH);
    // Get scroll info
    void (*ui_set_scroll_here_y)(float centerRatio);
    // Invisible button for custom hit-testing
    bool (*ui_invisible_button)(const char* id, float w, float h);
    // Draw colored rectangle (for selection highlights)
    void (*ui_draw_rect_filled)(float x, float y, float w, float h, float r, float g, float b, float a);
    // Get current scroll Y position (inside BeginChild, for virtual scrolling)
    float (*ui_get_scroll_y)();
    // Text input field. buf is modified in-place. hint is placeholder text (can be NULL).
    // Returns true if text was modified this frame.
    bool (*ui_input_text)(const char* id, char* buf, int bufSize, const char* hint);

    // ---- v12: Popup / context menu / item state ----
    // Open a popup with the given ID (call inside a ui_register_draw callback)
    void (*ui_open_popup)(const char* id);
    // Begin a popup. Returns true if the popup is open (render contents inside).
    bool (*ui_begin_popup)(const char* id);
    // End a popup (must be called if ui_begin_popup returned true)
    void (*ui_end_popup)();
    // Menu item. Returns true if clicked.
    bool (*ui_menu_item)(const char* label, const char* shortcut, bool selected, bool enabled);
    // Selectable item (for custom list items). Returns true if clicked.
    bool (*ui_selectable)(const char* label, bool selected);
    // Combo box. items is a null-separated list of strings. Returns true if changed.
    bool (*ui_combo)(const char* label, int* current, const char* items_separated_by_zeros);
    // Is the last submitted item hovered?
    bool (*ui_is_item_hovered)();
    // Is the last submitted item double-clicked?
    bool (*ui_is_item_double_clicked)();

    // ---- v13: Style variables and context menu ----
    // Push a scalar style variable (e.g. WindowRounding, FrameRounding).
    // target: ImGuiStyleVar_ enum value.
    void (*ui_push_style_var_float)(int target, float val);
    // Push a Vec2 style variable (e.g. WindowPadding, ItemSpacing).
    void (*ui_push_style_var_vec2)(int target, float x, float y);
    // Pop n style variables.
    void (*ui_pop_style_var)(int n);
    // Begin a popup context menu on the last submitted item (right-click).
    // Returns true if the popup is open (render menu contents inside).
    bool (*ui_begin_popup_context_item)(const char* id);

    // ---- v14: i18n and mouse position ----
    // Translate a key string using the application's i18n system.
    // Returns the translated string for the current language, or the key itself if not found.
    const char* (*tr)(const char* key);
    // Get the current mouse position in screen coordinates.
    void (*ui_get_mouse_pos)(float* x, float* y);
    // Get the current UI language code (e.g. "zh_CN", "en_US", "ja_JP").
    const char* (*get_language)();
    // Register a translation for a key in a specific language.
    // This allows plugins/lua scripts to add their own multilingual text.
    void (*add_translation)(const char* lang_code, const char* key, const char* value);
    // Remove a file from the image list by path and navigate to next/prev.
    // Returns 0 if list still has files, 1 if list is now empty (caller should exit).
    int (*remove_file_from_list)(const char* path);

    // ---- v15: Font control for plugin UI ----
    // Push the application's UI font (user-selected font + uiFontSize) onto ImGui font stack.
    // Use ui_pop_font() to restore. Ensures plugin text matches main UI appearance.
    void (*ui_push_font)();
    void (*ui_pop_font)();

    // ---- v16: Bass-burst drive (append-only; do not insert mid-struct) ----
    // intensity 0..1, remaining window seconds. remainSec<=0 clears the boost window.
    void (*set_bass_burst_drive)(float intensity01, float remainSec);

    // ---- v17: Mouse wheel / modifier for plugin UI (append-only) ----
    // Vertical mouse wheel delta this ImGui frame (ImGuiIO::MouseWheel). >0 = up.
    float (*ui_get_mouse_wheel)();
    // True while Ctrl is held (ImGuiIO::KeyCtrl).
    bool (*ui_key_ctrl)();

    // ---- v18: Soft vertical gradient rect (window-local, append-only) ----
    // Top edge uses aTop, bottom edge uses aBottom (same RGB). GPU-interpolated — no banding.
    void (*ui_draw_rect_gradient_v)(float x, float y, float w, float h,
                                    float r, float g, float b, float aTop, float aBottom);

    // ---- v19: Priority thumbnail request (append-only) ----
    // Same as request_thumbnail, but higher `priority` is decoded sooner.
    // Re-requesting the same path keeps the max priority seen so far.
    void (*request_thumbnail_pri)(const char* path, int maxDim, int priority);

    // Drop host-side thumbnail cache/queue entry (e.g. after Lua timeout or GPU eviction).
    // Does not free GPU textures — call free_thumbnail for those.
    void (*drop_thumbnail)(const char* path);

    // ---- v20: Grab current video frame (append-only) ----
    // Copies the current video frame to outBuf (RGBA, w*h*4 bytes).
    // outBuf must be pre-allocated by caller with at least w*h*4 bytes.
    // Fills *outW and *outH with frame dimensions.
    // Returns true on success. Only works when a video is loaded.
    bool (*grab_video_frame)(uint8_t* outBuf, int* outW, int* outH);

    // ---- v21: SoundField impact (append-only) ----
    // Airwave soundfield mode pushes spatial impact events for ripples/particles/softbody.
    // x: -1 (full left) ~ +1 (full right) stereo position
    // y: -1 (low freq/bottom) ~ +1 (high freq/top) frequency position
    // force: 0~1 normalized impact strength
    void (*soundfield_impact)(float x, float y, float force);

    // Consume pending soundfield impacts: fills outBuf with {x,y,force} triplets.
    // outBuf: caller-provided array of floats, bufSize = max number of triplets * 3
    // Returns number of impacts consumed (each impact = 3 floats).
    int (*soundfield_consume)(float* outBuf, int bufSize);

    // ---- v22: Copy file to system clipboard (CF_HDROP + CF_UNICODETEXT) ----
    // Places the file on the clipboard so it can be pasted in Explorer (as file)
    // or in text editors (as path text). Returns true on success.
    bool (*clipboard_copy_file)(const char* utf8Path);

    // ---- v23: Runtime add of a single media file to the image list (append-only) ----
    // Appends the file (if valid per current list mode and not already present),
    // re-sorts logically (Explorer natural order), and keeps the current item.
    // Use case: photo editor "Save As" produced a new file; the filmstrip then
    // reflects it after the editor exits. Main thread only. Returns true if added.
    bool (*add_file_to_list)(const char* utf8Path);

    // ---- v24: Memory image decoding via host pipeline (append-only) ----
    // Decode raw image bytes (JPEG/PNG/WebP/BMP/GIF/FCP/TIFF/HEIF etc.) to RGBA
    // using the host's unified decoder (same pipeline as decode_image_file).
    // Used for data with no file path (e.g. covers embedded in music tags).
    // maxDim: maximum dimension (0 = no limit, downsample large images)
    // outBuf: receives pointer to RGBA pixel data (caller must NOT free,
    //         valid until next decode_image_memory call — copy immediately)
    // outOrigW/outOrigH (nullable): original dimensions before downsampling.
    // Thread-safe. Returns true on success.
    bool (*decode_image_memory)(const uint8_t* data, int size, int maxDim,
                                uint8_t** outBuf, int* outW, int* outH,
                                int* outOrigW, int* outOrigH);

    // ---- v25: Display override with source path (append-only) ----
    // Same as set_display_override, plus declares the content's source file
    // path (UTF-8, may be NULL for unknown). The HOST alone decides how to
    // present the content from this push: e.g. if the source is an animated
    // file (GIF/animated WebP), the host plays the animation itself and the
    // pushed pixels serve only as the first-frame fallback. Plugins must NOT
    // poll or query cover state per frame — display decisions are host-only.
    bool (*set_display_override_src)(const uint8_t* rgba, int w, int h,
                                     const char* sourcePath);

    // ---- v26: Panel size scaling for adaptive font size (append-only) ----
    // Converts logical pixels (design size at base 15px font) to actual pixels,
    // scaled by uiFontSize/15 (>= 1.0). Use for fixed-size plugin panels so
    // content is not clipped when the user enlarges the UI font.
    float (*ui_px)(float logicalPx);

    // ---- v28: Mouse button state for plugin UI (append-only) ----
    // True while the given mouse button is held (ImGuiIO.MouseDown).
    // button: 0=Left, 1=Right, 2=Middle.
    bool (*ui_mouse_down)(int button);

    // ---- v27: Per-item width control (append-only) ----
    // Set the width of the NEXT submitted item (slider/checkbox frame/input etc.),
    // equivalent to ImGui::SetNextItemWidth(). Essential for adaptive panels:
    // long translated labels (e.g. English/German) shrink the interactive frame
    // instead of overflowing the panel. Consumed by the next item submission.
    void (*ui_set_next_item_width)(float itemWidth);

    // ---- v29: Lyrics rebuild request (append-only) ----
    // Request the host to rebuild lyrics sources for the given music
    // file (e.g. after a Lua script downloaded a new .lrc file beside it).
    // Thread-safe: enqueues the path; the host consumes it on the MAIN thread
    // (MusicLyrics state is not thread-safe). Actual rebuild happens within
    // the next rendered frame. Empty path is ignored.
    void (*rebuild_lyrics)(const char* musicPath);

    // ---- v30: Env singleton access + generic RPC (append-only) ----
    // Env 单例(全局状态统一注册表)的 JSON 访问:
    //   env_get_json(name) → 值 JSON 字符串(静态缓冲, 立即拷贝; 失败 nullptr)
    //   env_set_json(name, jsonVal) → 0=成功
    //   env_list_json(prefix) → 字段元信息数组 JSON(可为 nullptr=无前缀过滤)
    const char* (*env_get_json)(const char* name);
    int  (*env_set_json)(const char* name, const char* jsonVal);
    const char* (*env_list_json)(const char* prefix);
    // 通用 RPC: domain("app"/"env"/"particle"/"fbx"/...) + op + JSON 参数
    // → JSON 结果字符串(静态缓冲, 立即拷贝)
    const char* (*fcc_rpc)(const char* domain, const char* op,
                           const char* jsonArgs);

    // ---- v31: Shell thumbnail refresh (append-only) ----
    // 侧车封面(.fcc_cache/<完整文件名>.jpg)更新后资源管理器不刷新 — Windows
    // thumbcache 按源文件 mtime/size 签名缓存(SHCNE_UPDATEITEM 打不穿),
    // 唯一有效手段 = 源文件 mtime 前进 2s 改签名。本回调:
    //   1) sourcePath mtime +2s(仅前进, 不动内容)
    //   2) coverPath mtime := 源新 mtime — 保持 cache>=src 命中规则, 防
    //      shell 扩展判 miss 用默认帧重新生成覆盖刚设的封面
    //   3) SHChangeNotify(SHCNE_UPDATEITEM) 刷新视图
    // 返回 true=签名已变更(封面将在 explorer 下次取图时生效)。
    bool (*shell_refresh_thumbnail)(const char* sourcePath, const char* coverPath);

    // ---- v32: FPK/VFS (disk first, then .fpk resource pack) ----
    // vfs_read: buf==NULL 时只写 *outSize; 缓冲不足返回 2 且 *outSize=所需字节。
    // 返回 1=已拷贝, 2=需更大缓冲, 0=不存在, -1=错误。
    int (*vfs_read)(const char* path, void* buf, int bufCap, int* outSize);
    int (*vfs_exists)(const char* path);  // 1=文件存在
    int (*vfs_stat)(const char* path, int64_t* mtimeUnix, int64_t* size);
    // 列目录(含 fpk 虚拟项), JSON 同 list_files; 虚拟目录亦可列。
    int (*vfs_list)(const char* dir, char* outBuf, int outBufSize);

    // ---- v33: UI绘制回调活跃度 (append-only) ----
    // 在 ui_register_draw 回调内调用: 本回调本帧无实际绘制内容时传 false,
    // 宿主据此判定"无插件UI需要持续渲染" → 静态画面空闲休眠优化生效
    // (否则全速重绘+Present, 4K下每帧DWM合成~3ms纯浪费)。
    // 有任何绘制输出时传 true 恢复。不调用=恒视为活跃(向后兼容)。
    // 回调外调用: 应用于本插件全部绘制回调。
    void (*ui_draw_set_active)(bool active);

    // ---- v34: 扩展自注册RPC域桥 (append-only) ----
    // 插件 init 时调用一次注册桥函数(传 nullptr=清除注册)。
    // 桥: fccRpcDispatch 对未知域回调 bridge(domain, op, jsonArgs)
    // → JSON结果字符串(静态缓冲, 调用方立即拷贝) 或 nullptr=域未注册
    // (宿主回落"unknown domain"报错)。
    // 调用线程: HTTP线程或lua worker线程 — 插件实现需自行保证线程安全
    // (lua插件将非worker调用排队到lua worker串行执行, 同步等待≤10s)。
    void (*rpc_register_ext_bridge)(const char* (*bridge)(const char* domain,
                                                           const char* op,
                                                           const char* jsonArgs));

    // ---- v35: lua worker RPC调用者标记 (append-only) ----
    // lua插件 l_rpc 入口调用: 置位thread_local标记(实现见particle_ui.cpp),
    // rpcOnOwnerSync 据此对lua worker发起的粒子RPC用短超时(250ms) —
    // owner忙(全粒子组shader编译0.3~7s)时10s阻塞=lua worker全停
    // (tick/key/on_render冻结)。短超时快失败,lua侧重试节奏自然限流;
    // HTTP/其他线程保持10s(交互级)。
    void (*mark_rpc_caller_lua_worker)();

    // ---- v36: GPU驱动初始化串行锁桥 (append-only) ----
    // NV驱动对GL上下文/窗口创建持全局串行锁: 同进程并发的GL创建会互踢
    // (实测: 视频渲染线程rc_create首绑 vs 粒子worker glfwCreateWindow并发
    // → CreateWindow 13.7s + rc_create与worker后续MakeContextCurrent永久
    // 互卡 + 主线程消息泵12.7s(窗口忙碌) + 挂起加载永不补发(视频无画面))。
    // 宿主侧粒子worker窗口/热重载bg窗口已进命名互斥体FccGpuInitLock;
    // 视频插件的lite-GL ctx创建(预读槽)与rc_create(GL探测/首绑)经本桥
    // 同样入锁排队。timeoutMs有界等待; true=持锁(须gpu_init_lock_release
    // 归还); false=超时/失败(调用方无锁直跑, 与旧行为一致)。
    bool (*gpu_init_lock_acquire)(int timeoutMs);
    void (*gpu_init_lock_release)(void);
    // #9640续: 等待宿主GL窗口创建阶段完成(粒子worker窗口+共享窗+
    // MakeContextCurrent, 或粒子系统禁用/失败判定完成)。视频预读的mpv
    // 装载(解码器探测在驱动层创建D3D/CUDA对象)须排在其后 — 与worker
    // CreateWindow并发会互踢NV驱动全局锁(实测CreateWindow 8.7~13.7s+
    // 主线程消息泵7.7~12.7s忙碌)。maxMs有界; true=阶段完成, false=超时
    // (调用方照跑)。
    bool (*gl_window_phase_wait)(int maxMs);
    // #9640续: GL初始化风暴标记 — rc_create/lite-GL创建的驱动争用窗口内
    // 成对调用(Enter/Exit, RAII保证)。风暴期宿主跳过SetWindowRgn提交: 其
    // DWM同步实测卡数十秒, 且win32k锁饿死主线程消息泵(窗口忙碌40s)。
    void (*gl_storm_begin)();
    void (*gl_storm_end)();

    // ---- v37: 插件RPC域注册v2 (append-only) ----
    // v34 rpc_register_ext_bridge 的升级版: 带插件身份与声明的域清单,
    // 宿主 plugin RPC 域(plugin.list/rpc_domains/call)据此枚举与定向分发。
    //   plugin_name: 注册者插件名(如 "lua_bridge"; 空=拒绝)
    //   domains_csv: 当前声明的域, 逗号分隔(如 "game,tools"); 可多次调用
    //                刷新全量清单(lua侧 rpc_register 后同步); 空串=未声明
    //   bridge:      桥函数(签名同v34); 传 nullptr = 按 plugin_name 注销
    // 分发优先级: v37注册表域名匹配 → v34单桥(兼容) → unknown domain。
    // 调用线程: 插件自身线程(lua worker等) — 宿主侧注册表自带锁。
    void (*rpc_register_domains)(const char* plugin_name,
                                 const char* domains_csv,
                                 const char* (*bridge)(const char* domain,
                                                       const char* op,
                                                       const char* jsonArgs));

    // ---- v38: 看门狗心跳桥 (#9707/#9710, append-only) ----
    // 插件线程(如 mpv 渲染线程)经此注册/心跳; 宿主侧 relaxed 原子实现
    // (x86 普通 mov, 零性能损失)。register 返回槽句柄(供 beat); 旧宿主
    // (version<38)返回 -1, beat(-1) 安全无操作。
    int (*watchdog_register)(const char* name, const char* entry,
                             unsigned timeoutMs);
    void (*watchdog_beat)(int slot);
    // 线程退出时停检本槽 — 防已死线程的槽在超时后误报"卡死"。
    // beat(-1)/unregister(-1) 均安全无操作。
    void (*watchdog_unregister)(int slot);
    // 临时调整槽超时预算(#9711: 默认500ms纪律; 已知长操作如 rc_create
    // 最长60s/预读整文件装载 临时抬高, 事后复原)。
    void (*watchdog_set_timeout)(int slot, unsigned ms);

    // ---- v39: 上采样/抗锯齿器挂载 (#2100 DLSS插件, append-only) ----
    // 插件(DLSS等)注册全屏处理回调: Present 路径 sceneTex→backbuffer,
    // 优先于内置直拷。同分辨率(DLAA 模式 AI 抗锯齿)或未来低→高
    // 超分。回调在渲染线程(主线程) Present 时调用, 必须同步完成并返回:
    //   true  = 已处理 backbuffer 内容(跳过内置直拷)
    //   false = 本帧不处理(回退内置路径; 插件可按需逐帧决策)
    // device/context: ID3D11Device*/ID3D11DeviceContext*
    // src/dst: ID3D11Texture2D* (src=sceneTex 离屏场景, dst=backbuffer)
    // reset: 场景/尺寸切换等时序断裂(插件应重置时序累积历史)
    // 传 nullptr 注销。
    void (*register_upscaler)(FccUpscaleFn upscale);

    // ---- v40: 输入状态查询 (#10830, append-only) ----
    // 键盘单键当前是否按下。glfwKey: GLFW键码(与 events 键事件/key_code()
    // 同键空间)。权威源=宿主WndProc驱动状态(失焦清零, 注入键同步)。
    // 任意线程可调(读取容忍一帧陈旧)。
    bool (*key_down)(int glfwKey);
    // 鼠标单键当前是否按下。button编码与 events 鼠标事件一致:
    // 0=左 1=中 2=右。源=GetAsyncKeyState系统电平(与宿主拖拽判定同源)。
    // 任意线程可调。
    bool (*mouse_down)(int button);

    // ---- v41: i18n自定义语种注册 (#2400, append-only) ----
    // 注册自定义语种(code+显示名)进可选列表(设置面板可见可选), 配合v14
    // add_translation填译文。宿主i18n互斥锁保护, 任意线程可调。
    void (*add_language)(const char* code, const char* name);
    // 从任意路径读取语言配置json合并入运行期表(合并项=运行期注册级:
    // 覆盖既有, 官方res/i18n懒加载不得覆盖)。json形态: 单语种
    // {"name"?:..,"translations":{...}}(此时lang_code必需) /
    // {"languages":{code:{name,translations}}} / dumpAll{code:{...}}。
    // 合并≥1条返回true。任意线程可调。
    bool (*load_language_file_json)(const char* path_utf8, const char* lang_code);
    // 当前可选语种JSON: [{"code":..,"name":..(显示名,空=code)},...]。
    // 静态缓冲—有效期至下次调用(同get_language规则)。
    const char* (*list_languages_json)();
    // 切换当前UI语言到已注册code(设置面板语言radio完全同语义:
    // 应用+持久化fcc.json; 内部经主线程执行。#2624: language.json已废除)。
    bool (*set_language)(const char* code);

    // ---- v42: 子菜单 + 文件列表排序 (#12470, append-only) ----
    // 弹出菜单内的子菜单（须在 ui_begin_popup* 返回 true 的作用域内成对
    // 使用：ui_begin_menu 返回 true 后渲染子项，最后调用 ui_end_menu）。
    bool (*ui_begin_menu)(const char* label, bool enabled);
    void (*ui_end_menu)();
    // 按模式重排当前文件列表并保持当前项锚定(同文件新下标)：
    // mode 0=名称(Explorer自然序) 1=时间(mtime) 2=类型(扩展名) 3=大小(字节)；
    // ascending 非0=升序。列表物理序即胶片条/图片预读/视频预读的邻近序，
    // 重排后一切邻居判断自动跟随。必须主线程(ImGui帧内)调用。
    void (*sort_file_list)(int mode, int ascending);
    // 查询当前文件列表排序 spec（供菜单勾选态）。
    void (*get_file_sort_spec)(int* outMode, int* outAscending);

    // ---- v43: 最近提交项右侧的矢量对勾 (#12470续, append-only) ----
    // 在最近提交的菜单项/控件矩形右侧绘制 ImGui 原生矢量对勾(与
    // MenuItem selected 同款 RenderCheckMark 绘制 — 纯矢量, 不依赖
    // 任何字体字形, 全语言字体环境渲染一致)。须在 ui_menu_item 等
    // 提交项后立即调用(ImGui帧内)。
    void (*ui_draw_item_checkmark)();

    // ---- v44: Shift 修饰键状态 (#12488 滚轮缩放1像素步进, append-only) ----
    // 当前Shift键是否按下(与 ui_key_ctrl 同源: ImGui IO键态)。插件UI滚轮的
    // 精细步进(如预览条缩略图按1像素缩放)需要读取。须在ImGui帧内调用。
    bool (*ui_key_shift)();

    // ---- v45: 主窗口句柄 (#2665 wid视频窗整合, append-only) ----
    // 返回 fcc 主窗口 HWND(视频wid窗的位置同步/z-order/输入转发锚点)。
    // 非Windows平台返回 nullptr。
    void* (*get_main_hwnd)();

    // ---- v46: Node/Entity 引擎通道 (refine-plan P0, append-only) ----
    // 引擎通用 JSON RPC(引擎自举详见 engine/engine_rpc.h op 协议注释):
    //   op: classes/create/find/info/get/set/list_props/list_signals/emit/
    //       on/off/poll_events/destroy/rename/tree/stats
    // 返回静态 thread_local 缓冲 JSON 字符串(立即拷贝); 失败 {"error":..}。
    // 任意线程可调: 内部经 mainThreadSync 路由主线程执行(Node 树仅主
    // 线程访问的红线, refine-plan §3.5)。
    const char* (*engine_rpc)(const char* op, const char* jsonArgs);

    // ---- v47: 缩略图代际查询 (#2797 预览条实时刷新, append-only) ----
    // 返回 path 当前内存缓存条目的 readySeq(>0=有新一代像素待取),
    // 0=无就绪条目(poll_thumbnail 是 one-shot: 取走后内存条目删除,
    // 重新生成 publish 后条目复活且 seq 前进)。Lua 预览条对已显示
    // (state=ready)条目低频查询, seq>0 → 释放旧纹理重新 request+poll
    // = 旋转/特效/封面更新后预览条实时刷新。任意线程可调(内部有锁)。
    uint64_t (*thumbnail_revision)(const char* path);

    // ---- v48: 插件格式系统默认关联 (#2940, append-only) ----
    // 插件声明「把 ext 设为系统默认打开程序」: 主体内部走设置页勾选完全
    // 同链(ProgID键树→.ext默认值→UserChoice/UserChoiceLatest+Hash→
    // OpenWithProgids→闭环权威复查), 与手动勾选效果一致。ext 带点/不带点
    // 均可(如 ".heic")。门控内聚在主体侧(插件零配置知识):
    //   1) 设置「文件关联→自动」总开关(association.auto_associate)关闭时跳过;
    //   2) 用户在设置页显式取消过该扩展名关联后不再自动重关(尊重用户意愿);
    //   3) 已是 fcc 默认时幂等跳过(不重写 UserChoice 避免无谓竞态)。
    // 返回: 0=失败/参数空(非Windows恒0) 1=本次新设为默认
    //       2=已是 fcc 默认(幂等) 3=跳过(「自动」关或用户已取消过)。
    // 插件加载不应依赖本结果(失败仅日志不阻断)。任意线程可调(内部串行化)。
    int (*register_system_association)(const char* ext);

    // ---- v49: 查看器条目快照 (#2923 多页格式预览条, append-only) ----
    // 返回当前查看器列表的 JSON 快照(静态 thread_local 缓冲, 立即拷贝):
    //   {"count":N,"current":I,"entries":[{"src":"D:\\x\\a.pdf#p3","page":3},...]}
    // 多页插件格式文件已展开为逐页虚拟条目(src 含 "#pN" 页键, page=页号,
    // 普通条目 page=-1)。任意线程可调(内部经 mainThreadSync 主线程执行,
    // 条目变更均发生在主线程)。
    const char* (*get_viewer_entries)();

} FccHostApi;

// ============================================================================
// Plugin API — functions the plugin must implement
// ============================================================================
typedef struct FccPluginApi {
    uint32_t version;
    FccPluginCategory category;

    // Plugin name (e.g. "mpv_player", "opencv_sr", "my_plugin")
    const char* name;
    // Plugin description
    const char* description;

    // Lifecycle
    bool (*init)(const FccHostApi* host);
    void (*shutdown)();
    // Called every frame (optional, can be NULL)
    void (*update)(double curTime);

    // ---- Category-specific function pointer table ----
    // The host interprets these based on category:
    //
    // FCC_CAT_VIDEO:        cast to FccVideoPluginFuncs*
    // FCC_CAT_IMAGE_PROC:   cast to FccImageProcPluginFuncs*
    // FCC_CAT_FILE_FORMAT:  cast to FccFileFormatPluginFuncs*
    // FCC_CAT_RENDERER:     cast to FccDisplayPluginFuncs*
    // FCC_CAT_PHYSICS:      cast to FccPhysicsPluginFuncs*
    // others: currently unused, set to NULL
    const void* funcs;

    // ---- Command-line subcommand handler ----
    // Called when user invokes: fcc <subcommand> [args...]
    // argc/argv are the full command line (argv[0]=exe, argv[1]=subcommand)
    // Returns 0 if handled, -1 if not recognized
    int (*handle_command)(int argc, char** argv);

    // Reserved for future use
    void* reserved[7];

} FccPluginApi;

// ============================================================================
// Category-specific function tables
// ============================================================================

// ---- Video plugin functions ----
typedef struct FccVideoPluginFuncs {
    void*  (*create)();
    void   (*destroy)(void* handle);
    bool   (*init)(void* handle, bool useDx11);
    void   (*shutdown)(void* handle);
    bool   (*load_file)(void* handle, const char* path, double startTime, bool paused);
    bool   (*render_to_sw)(void* handle, uint8_t* out, int w, int h);
    bool   (*render_to_fbo)(void* handle, unsigned int fbo, int w, int h);
    bool   (*is_ready)(void* handle);
    bool   (*has_video)(void* handle);
    bool   (*has_audio)(void* handle);
    bool   (*first_frame_ready)(void* handle);
    bool   (*file_changed)(void* handle);
    int    (*frame_w)(void* handle);
    int    (*frame_h)(void* handle);
    void   (*set_volume)(void* handle, int vol);
    int    (*volume)(void* handle);
    void   (*seek)(void* handle, double seconds);
    void   (*seek_relative)(void* handle, double delta);
    void   (*set_speed)(void* handle, double speed);
    double (*speed)(void* handle);
    void   (*toggle_pause)(void* handle);
    void   (*set_paused)(void* handle, bool paused);
    bool   (*is_paused)(void* handle);
    double (*duration)(void* handle);
    double (*position)(void* handle);
    void   (*set_loop)(void* handle, bool loop);
    bool   (*loop)(void* handle);
    int    (*track_count)(void* handle);
    bool   (*track_info)(void* handle, int idx,
                         char* type, int type_sz, int* id,
                         char* title, int title_sz, char* lang, int lang_sz, bool* selected);
    void   (*set_sid)(void* handle, int id);
    int    (*get_sid)(void* handle);
    void   (*set_aid)(void* handle, int id);
    int    (*get_aid)(void* handle);
    int    (*audio_channels)(void* handle);
    void   (*set_audio_channels)(void* handle, const char* mode);
    void   (*audio_channel_mode)(void* handle, char* buf, int sz);
    // #9640 两阶段init(尾部追加, 同包构建ABI一致): mpv_initialize 在GPU高负载
    // 下可达18~30s, 原单阶段 init 主线程同步执行→tryCompletePendingVideo 单帧
    // 卡死→窗口忙碌。begin(主线程快)+core后台+finish(主线程快)。可空指针
    // (老路径/未支持时调用方回退同步 init)。
    bool   (*init_begin)(void* handle, bool useDx11);
    bool   (*init_core_done)(void* handle);
    bool   (*init_core_failed)(void* handle);
    bool   (*init_finish)(void* handle);
    // #9640: rc进行中挂起的加载(loadfile命令被rc_create的mpv内部锁阻塞,
    // 挂起由主线程tryCompletePendingVideo轮询在rc完成后补发)
    bool   (*has_pending_load)(void* handle);
    void   (*flush_pending_load)(void* handle);
    // #9640续: 挂起路径校验与过期丢弃 — 补发前校验挂起路径仍为当前文件,
    // 用户已切走时丢弃(补发旧文件=错画面闪烁)。可空指针(老表视为恒匹配)。
    bool   (*pending_load_matches)(void* handle, const char* path);
    void   (*drop_pending_load)(void* handle);
    // (#2635) 装载请求在途(已受理未出首帧) — 宿主缩略图并发调度区分「主媒体
    // 装载期(让路)」与「无主媒体(CLI --gen-thumb / 看图模式, 全速)」。可空指针
    // (老表回退 false=按无装载处理, 宁可全速不可死锁)。
    bool   (*has_load_in_flight)(void* handle);
} FccVideoPluginFuncs;

// ---- Image processing plugin functions ----
typedef struct FccImageProcPluginFuncs {
    bool   (*init)(const char* modelPath, const char* gpuDevice,
                   int tileSize, int tileOverlap, int memoryPct);
    void   (*shutdown)();
    void   (*submit)(const char* cacheKey,
                     const uint8_t* rgbaPixels, int texW, int texH,
                     int regionX, int regionY, int regionW, int regionH,
                     int srLevel, const char* imageSource);
    void   (*submit_multilevel)(const char* cacheKey, const char* prevCacheKey,
                                int regionX, int regionY, int regionW, int regionH,
                                int srLevel, const char* imageSource);
    bool   (*has_result)();
    bool   (*pop_result)(void* out);   // out = SrPluginResult-compatible struct
    void   (*free_result)(void* result);
    bool   (*has_cached)(const char* key);
    bool   (*pop_cached)(const char* key, void* out);
    void   (*clear_cache_for_image)(const char* imageSource);
    void   (*clear_all_cache)();
    size_t (*cache_size_bytes)();
    bool   (*is_busy)();
    bool   (*is_ready)();
    bool   (*has_pending)();

    // ---- v3: image analysis (OpenCV-powered, callable from host without OpenCV) ----
    // Analyze SR result quality by comparing original region with upscaled result.
    // origRgba: original image RGBA pixels (full texture)
    // srRgba: SR result RGBA pixels
    // regionX/Y/W/H: the region in origRgba that was upscaled
    // Returns analysis text in outBuf (JSON-like key=value pairs).
    // Returns true on success.
    bool (*analyze_compare)(const uint8_t* origRgba, int origW, int origH,
                            const uint8_t* srRgba, int srW, int srH,
                            int regionX, int regionY, int regionW, int regionH,
                            char* outBuf, int outBufSize);
} FccImageProcPluginFuncs;

// ---- File format plugin functions (v4) ----
// Plugins that provide custom file format support (images, audio, documents, etc.)
typedef struct FccFileFormatPluginFuncs {
    // Query if this plugin can handle a given file extension
    // ext: lowercase with dot, e.g. ".heic", ".avif"
    // Returns true if supported
    bool (*can_handle)(const char* ext);
    // Decode a file to RGBA pixels (image formats)
    // Returns true on success. Caller must free *outPixels via free_pixels.
    bool (*decode_image)(const char* path, uint8_t** outPixels,
                         int* outW, int* outH, int* outOrigW, int* outOrigH);
    // Free pixels allocated by decode_image
    void (*free_pixels)(void* pixels);
    // Encode RGBA pixels to a file in the plugin's format
    // quality: 1-100 (format-dependent), -1=default
    bool (*encode_image)(const char* path, const uint8_t* rgba,
                         int w, int h, int quality);
    // Get metadata for a file (EXIF, dimensions, etc.) as JSON string
    // Returns true on success, fills outBuf
    bool (*get_metadata)(const char* path, char* outBuf, int outBufSize);
    // Create a thumbnail/preview for a file (decode at reduced resolution)
    // maxDim: maximum width or height in pixels
    bool (*create_thumbnail)(const char* path, uint8_t** outPixels,
                             int* outW, int* outH, int maxDim);

    // ---- Audio support ----
    // Decode audio file to raw PCM samples (interleaved float32)
    // Returns true on success
    bool (*decode_audio)(const char* path, float** outSamples,
                         int* outSampleRate, int* outChannels, int64_t* outFrameCount);
    void (*free_audio)(void* samples);

    // ---- File analysis/conversion ----
    // Convert a file from one format to another
    // srcPath: input file, dstPath: output file (extension determines format)
    // options: JSON string with conversion options (quality, resize, etc.)
    // progress: callback (0.0-1.0), can be NULL
    bool (*convert_file)(const char* srcPath, const char* dstPath,
                         const char* options, void (*progress)(float, void*), void* userdata);
    // Extract specific content from a file (e.g. page from PDF, frame from video)
    // pageIndex: 0-based page/frame index
    bool (*extract_page)(const char* path, int pageIndex,
                         uint8_t** outPixels, int* outW, int* outH);
    // Get page/frame count for multi-page formats (PDF, TIFF, animated WEBP)
    int (*page_count)(const char* path);

    // ---- Editable project bridge (v47) ----
    // 通用编辑提供者协议(任何插件格式受益, 宿主零插件格式知识):
    // 宿主编辑入口对非原生格式请求"可编辑工程", 插件产出 .fcc 工程文件路径;
    // 宿主原生编辑该工程; 保存后宿主按工程 metadata 的 fcc_edit_source 键
    // 调 save_back_to_source 把编辑结果写回原源文件。
    // 返回值生命周期: make_edit_project 返回静态缓冲(宿主立即拷贝), NULL=不支持
    const char* (*make_edit_project)(const char* source_path);
    // source_path: 原源文件(即工程 metadata fcc_edit_source 的值)
    // project_path: 编辑后的 .fcc 工程路径(插件从工程读全部写回参数)
    // 返回 1=成功 0=失败
    int (*save_back_to_source)(const char* source_path, const char* project_path);
} FccFileFormatPluginFuncs;

// ---- Display/rendering plugin functions (v4) ----
// Plugins that can modify or completely override the display output
typedef struct FccDisplayPluginFuncs {
    // Called before rendering each frame, plugin can provide custom pixels
    // Return true to override the display with outRgba, false for normal rendering
    // Called every frame, must be fast
    bool (*pre_render)(double curTime, const uint8_t** outRgba, int* outW, int* outH);
    // Called after rendering, plugin can post-process the FBO
    // fboRgba: pointer to FBO pixel data (read-only, copy if needed)
    void (*post_render)(double curTime, const uint8_t* fboRgba, int w, int h);
    // Called when the display texture changes (new image loaded)
    void (*on_texture_changed)(const char* source, int w, int h);
} FccDisplayPluginFuncs;

// ---- Physics plugin functions (v4) ----
// Plugins that can take over or modify the physics simulation
typedef struct FccPhysicsPluginFuncs {
    // Called before each physics update step
    // dt: delta time in seconds
    // Can modify forces, apply impulses, etc. via host API callbacks
    void (*pre_update)(double curTime, float dt);
    // Called after each physics update step
    void (*post_update)(double curTime, float dt);
    // Custom physics step: completely replace the built-in physics
    // Return true if handled (host skips its own physics), false to use built-in
    bool (*custom_step)(double curTime, float dt,
                        float* positions, float* velocities, int particleCount);
    // Called when physics parameters change
    void (*on_params_changed)(float gravity, float mass, float damping,
                              float stiffness, float springK);
} FccPhysicsPluginFuncs;

// ============================================================================
// Entry point: Every plugin DLL must export this function
// Returns pointer to static FccPluginApi struct, or NULL on failure
// ============================================================================
const FccPluginApi* fcc_plugin_get_api(void);

#ifdef __cplusplus
}
#endif
