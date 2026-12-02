// ============================================================================
// fcc Plugin API v44 - Standard Third-Party Plugin Interface
//
// Design principles:
// 1. Pure DLL - no headers needed by plugin developers
// 2. Plugin exports ONE function: fcc_plugin_get_api() returning a struct
// 3. Host provides an FccHostApi struct to the plugin for callbacks
// 4. ABI stable via explicit C interface + version field
// 5. FccHostApi is append-only at the tail, FCC_PLUGIN_API_VERSION
//    = the current layout version (largest tail-append sequence number,
//    matching the vN history markers below):
//      - the header version a plugin was compiled against determines the
//        FccHostApi field range it can see;
//      - old plugins (smaller version) only read front fields and are
//        naturally compatible on newer hosts;
//      - a plugin should check host->version >= the required vN in init
//        before calling that vN function;
//      - the host rejects plugins with version > FCC_PLUGIN_API_VERSION
//        (they may read out of bounds).
//   v37 exception: the v32~v36 python_* 4 fields were removed (python
//   plugin dropped) — a mid-struct layout change, so MIN moved to 37 and
//   all older-layout plugins are rejected (field misalignment = crash).
//   v47: FccFileFormatPluginFuncs tail-appended make_edit_project/
//   save_back_to_source (generic edit provider protocol; host treats
//   them as null when version < 47; struct copies are version-truncated
//   to prevent out-of-bounds reads in old plugins).
//   v48: FccHostApi tail-appended register_system_association (plugin
//   file-format system default association declaration: the host core
//   walks the same checkbox chain setting UserChoice+Hash; the "auto"
//   toggle and user-intent gating live in the core — generic for any
//   plugin format, core keeps zero format knowledge).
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
//
// ============================================================================
// Plugin Publishing & Market Distribution (standard workflow)
// ----------------------------------------------------------------------------
// This section targets plugin authors: how to publish a plugin that users
// can search and install with one click, following the fcc market
// mechanics (src/plugin_market.cpp is the implementation reference).
// The whole pipeline is serverless — publishing = pushing to GitHub,
// distribution = users download the repository zip directly.
//
// ---- Publishing workflow (plugin author) ----
// 1. The repository name MUST start with the "fcc-plugin-" prefix
//    (e.g. fcc-plugin-pdf). The market only searches/lists repositories
//    with this prefix (the "fcc-extension-" prefix = Lua extension,
//    installed as a whole package under extensions/ — not for this C
//    plugin API). GitHub is globally visible, any account can publish.
// 2. Implement the plugin DLL per this header's protocol: export exactly
//    fcc_plugin_get_api() returning the FccPluginApi struct; set
//    name/category etc. fields in init().
// 3. The compiled DLL MUST be committed into the repository (any
//    directory depth works; repository root or a fixed release folder is
//    recommended). The installer extracts ALL *.dll inside the zip and
//    flattens file names into the host plugins/ directory — a
//    source-only repository without a DLL cannot be installed.
// 4. Name the plugin starting with "fcc_" (e.g. fcc_pdf_plugin.dll):
//    the host only loads fcc_*.dll under plugins/ (libmpv-2.dll
//    excluded); a DLL without the fcc_ prefix lands on disk but is
//    never scanned or loaded.
// 5. Dependency DLLs (e.g. pdfium.dll) go into the same repository —
//    they are extracted and flattened the same way, living next to the
//    plugin DLL in plugins/, resolved naturally by the LoadLibrary
//    search path.
// 6. (Optional) fcc_market.json at the repository root = paid
//    declaration:
//    {"paid":true, "price":"$2", "trial_days":30, "pay_url":"...",
//    "id":"optional custom bookkeeping id"} — installed as
//    plugins/<dll base name>.market.json; free plugins simply omit it.
// 7. Push to the default branch (main/master) and the release is live.
//    Version update = a new commit push (plugins currently have no
//    pushed_at update badge — users re-download to update; extension
//    packages do have an [Update] badge, plugin support may follow).
//
// ---- User install workflow ----
// 1. fcc Settings -> "Extensions" page: the search box lists all GitHub
//    fcc-plugin-*/fcc-extension-* repositories (sorted by stars); or
//    type "owner/repo" / a repository URL directly.
// 2. Click download: the host tries [codeload direct, gh-proxy mirror]
//    x [proxy, bypass-proxy] candidates in order to fetch the
//    repository zip -> in-memory unzip -> all *.dll flattened into
//    plugins/ -> paid declaration written. DLLs locked at runtime go
//    through the *.dll.new placeholder.
// 3. Restart fcc to take effect: startup scans plugins/fcc_*.dll and
//    loads them (*.dll.new placeholders are swapped in automatically).
// 4. Disable/Enable: the toggle on the plugin row in the "Extensions"
//    page (= config plugins.switches[<dll file name>]); takes effect
//    after restart (disabled = startup scan skips that dll).
// 5. Remove: the delete button on the plugin row -> the dll is renamed
//    *.dll.deleted (when loaded at runtime), fully removed after
//    restart. Built-in components (fcc_mpv/webm/lua/videoenc_plugin.dll,
//    libmpv-2.dll) refuse deletion.
// 6. The details link opens the repository page in the browser (the
//    README shows usage).
// ============================================================================

// ============================================================================

#pragma once
#include <stdint.h>
#include <stdbool.h>

// v39: fullscreen upscale / anti-alias callback (#2100 DLSS plugin) —
// Present path sceneTex->backbuffer, takes priority over built-in FXAA.
// Called synchronously on the render thread.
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

// (#2933) Host navigation event (broadcast via input_register callbacks):
// key = navigation intent (+1/-1 = next/prev_image, +2/-2 = page down/up,
// +3/-3 = last/first_image). The host broadcasts this before executing the
// image navigation intents (showImageSkipSmall/Page/First/Last); a plugin
// returning true = handled (e.g. a multi-page document flips pages inside
// the document), the host skips the directory switch; returning false =
// the host continues the original navigation. Main-thread synchronous (do
// not call host navigation again inside the callback).
#define FCC_EVENT_NAVIGATE 102

// ============================================================================
// API Version
// ============================================================================
// = the current FccHostApi layout version (largest tail-append vN history
// marker below). The host rejects plugins with version > this value; from
// v37 the mid-struct python_* fields were removed — the layout is
// incompatible with all of v4~v36, MIN=37 rejects older-layout plugins
// (only same-layout versions can load).
#define FCC_PLUGIN_API_VERSION 53
// The minimum plugin version the host accepts (v37: python_* field removal
// = mid-struct layout change; older plugins reading fields at old offsets
// are guaranteed misaligned — rejected on load with a log hint to update
// the plugin)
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
    FCC_CAT_SCRIPT       = 7,   // Script bridge (lua; was python before v37, value unchanged)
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
    void  (*viewer_set_scale_direct)(float s); // set scale directly, skipping animation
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
    // Set menu item placement: show after this built-in label (e.g. "Video Frame Grab")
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
    //             102=FCC_EVENT_NAVIGATE (host navigation event, see macro
    //             at top; return true = handled)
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
    // category: display category for grouping in settings (e.g. "Music Cover")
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
    // JSON access to the Env singleton (unified global state registry):
    //   env_get_json(name) -> value JSON string (static buffer, copy
    //                         immediately; nullptr on failure)
    //   env_set_json(name, jsonVal) -> 0 on success
    //   env_list_json(prefix) -> field metadata array JSON (nullptr = no
    //                            prefix filter)
    const char* (*env_get_json)(const char* name);
    int  (*env_set_json)(const char* name, const char* jsonVal);
    const char* (*env_list_json)(const char* prefix);
    // Generic RPC: domain ("app"/"env"/"particle"/"fbx"/...) + op + JSON
    // args -> JSON result string (static buffer, copy immediately)
    const char* (*fcc_rpc)(const char* domain, const char* op,
                           const char* jsonArgs);

    // ---- v31: Shell thumbnail refresh (append-only) ----
    // Explorer does not refresh after a sidecar cover (.fcc_cache/<full
    // file name>.jpg) update — Windows thumbcache keys on the source
    // file's mtime/size signature (SHCNE_UPDATEITEM cannot punch through).
    // The only effective fix = advance the source file mtime by 2s to
    // change the signature. This callback:
    //   1) sourcePath mtime +2s (forward only, content untouched)
    //   2) coverPath mtime := new source mtime — keeps the cache>=src hit
    //      rule, preventing the shell extension from treating it as a
    //      miss and regenerating a default frame over the just-set cover
    //   3) SHChangeNotify(SHCNE_UPDATEITEM) refreshes the view
    // Returns true = signature changed (cover takes effect the next time
    // explorer fetches the image).
    bool (*shell_refresh_thumbnail)(const char* sourcePath, const char* coverPath);

    // ---- v32: FPK/VFS (disk first, then .fpk resource pack) ----
    // vfs_read: when buf==NULL only writes *outSize; returns 2 with
    // *outSize = required bytes when the buffer is too small.
    // Returns 1=copied, 2=larger buffer needed, 0=not found, -1=error.
    int (*vfs_read)(const char* path, void* buf, int bufCap, int* outSize);
    int (*vfs_exists)(const char* path);  // 1 = file exists
    int (*vfs_stat)(const char* path, int64_t* mtimeUnix, int64_t* size);
    // List directory (including fpk virtual items), JSON same as
    // list_files; virtual directories can be listed too.
    int (*vfs_list)(const char* dir, char* outBuf, int outBufSize);

    // ---- v33: UI draw callback activity (append-only) ----
    // Call inside the ui_register_draw callback: pass false when this
    // frame produced no actual draw content; the host then treats it as
    // "no plugin UI needs continuous rendering" -> the static-image idle
    // sleep optimization kicks in (otherwise full-speed redraw+Present,
    // ~3ms pure waste per frame in DWM compositing at 4K).
    // Pass true to resume when any draw output exists. Not calling =
    // always treated as active (backward compatible).
    // Called outside the callback: applies to all draw callbacks of this
    // plugin.
    void (*ui_draw_set_active)(bool active);

    // ---- v34: Extension self-registered RPC domain bridge (append-only) ----
    // Call once during plugin init to register the bridge function
    // (nullptr = clear registration).
    // Bridge: fccRpcDispatch calls bridge(domain, op, jsonArgs) for
    // unknown domains -> JSON result string (static buffer, caller copies
    // immediately) or nullptr = domain not registered (host falls back to
    // "unknown domain" error)
    // Calling thread: HTTP thread or lua worker thread — the plugin
    // implementation must guarantee its own thread safety (lua plugins
    // queue non-worker calls to the lua worker for serialized execution,
    // synchronous wait <= 10s).
    void (*rpc_register_ext_bridge)(const char* (*bridge)(const char* domain,
                                                           const char* op,
                                                           const char* jsonArgs));

    // ---- v35: lua worker RPC caller marker (append-only) ----
    // Called at the lua plugin l_rpc entry: sets a thread_local marker
    // (implementation in particle_ui.cpp); rpcOnOwnerSync uses it to apply
    // a short timeout (250ms) to particle RPCs issued from the lua worker —
    // when the owner is busy (full particle-group shader compilation
    // 0.3~7s), a 10s block would stall the whole lua worker (tick/key/
    // on_render frozen). Short timeout fails fast, and the natural retry
    // rhythm on the lua side self-throttles; HTTP/other threads keep 10s
    // (interactive grade).
    void (*mark_rpc_caller_lua_worker)();

    // ---- v36: GPU driver init serialization lock bridge (append-only) ----
    // The NV driver holds a global serialization lock on GL context/window
    // creation: concurrent GL creation in the same process can evict each
    // other (measured: video render thread rc_create first-bind vs particle
    // worker glfwCreateWindow concurrency -> CreateWindow 13.7s + rc_create
    // and the worker's later MakeContextCurrent permanently interlock +
    // main thread message pump 12.7s busy + pending load never re-issued
    // (video shows nothing)). Host-side particle worker window / hot-reload
    // bg window already sit in the named mutex FccGpuInitLock; the video
    // plugin's lite-GL ctx creation (prefetch slot) and rc_create (GL
    // probe/first-bind) queue into the same lock through this bridge.
    // timeoutMs is a bounded wait; true = lock held (must release via
    // gpu_init_lock_release); false = timeout/failure (caller runs without
    // the lock, same as the old behavior).
    bool (*gpu_init_lock_acquire)(int timeoutMs);
    void (*gpu_init_lock_release)(void);
    // #9640 follow-up: wait for the host GL window creation phase to
    // finish (particle worker window + shared window + MakeContextCurrent,
    // or particle system disabled/failed determination). The video
    // prefetch's mpv load (decoder probing creates D3D/CUDA objects at the
    // driver level) must run after it — concurrent with the worker's
    // CreateWindow it evicts the NV driver global lock (measured
    // CreateWindow 8.7~13.7s + main thread message pump 7.7~12.7s busy).
    // maxMs bounded; true = phase complete, false = timeout (caller runs
    // anyway).
    bool (*gl_window_phase_wait)(int maxMs);
    // #9640 follow-up: GL init storm marker — call in pairs
    // (Enter/Exit, RAII guaranteed) inside the driver contention window
    // of rc_create/lite-GL creation. During the storm the host skips
    // SetWindowRgn commits: its DWM sync measured tens of seconds stuck,
    // and the win32k lock starves the main thread message pump (window
    // busy 40s).
    void (*gl_storm_begin)();
    void (*gl_storm_end)();

    // ---- v37: Plugin RPC domain registration v2 (append-only) ----
    // Upgrade of v34 rpc_register_ext_bridge: carries plugin identity and
    // the declared domain list; the host plugin RPC domain
    // (plugin.list/rpc_domains/call) enumerates and dispatches by it.
    //   plugin_name: registering plugin name (e.g. "lua_bridge"; empty =
    //                rejected)
    //   domains_csv: currently declared domains, comma separated (e.g.
    //                "game,tools"); can be called repeatedly to refresh
    //                the full list (synced after lua-side rpc_register);
    //                empty string = undeclared
    //   bridge:      bridge function (same signature as v34); nullptr =
    //                unregister by plugin_name
    // Dispatch priority: v37 registry domain match -> v34 single bridge
    // (compat) -> unknown domain.
    // Calling thread: the plugin's own thread (lua worker etc.) — the
    // host-side registry has its own lock.
    void (*rpc_register_domains)(const char* plugin_name,
                                 const char* domains_csv,
                                 const char* (*bridge)(const char* domain,
                                                       const char* op,
                                                       const char* jsonArgs));

    // ---- v38: Watchdog heartbeat bridge (#9707/#9710, append-only) ----
    // Plugin threads (e.g. the mpv render thread) register/beat through
    // this; host side is a relaxed-atomic implementation (plain x86 mov,
    // zero performance cost). register returns a slot handle (for beat);
    // old hosts (version<38) return -1, beat(-1) is a safe no-op.
    int (*watchdog_register)(const char* name, const char* entry,
                             unsigned timeoutMs);
    void (*watchdog_beat)(int slot);
    // Stops checking this slot on thread exit — prevents a dead thread's
    // slot from falsely reporting "stuck" after a timeout.
    // beat(-1)/unregister(-1) are both safe no-ops.
    void (*watchdog_unregister)(int slot);
    // Temporarily adjust a slot's timeout budget (#9711: default 500ms
    // discipline; known long ops like rc_create up to 60s / prefetch whole-
    // file loading raise it temporarily, restore afterwards).
    void (*watchdog_set_timeout)(int slot, unsigned ms);

    // ---- v39: Upscaler / anti-aliaser mount (#2100 DLSS plugin, append-only) ----
    // A plugin (DLSS etc.) registers a fullscreen processing callback:
    // Present path sceneTex->backbuffer, ahead of the built-in direct
    // copy. Same resolution (DLAA mode AI anti-alias) or future low->high
    // upscaling. The callback is invoked on the render thread (main
    // thread) at Present and must complete synchronously and return:
    //   true  = backbuffer content handled (skip built-in direct copy)
    //   false = skip this frame (fall back to built-in path; the plugin
    //           may decide per-frame)
    // device/context: ID3D11Device*/ID3D11DeviceContext*
    // src/dst: ID3D11Texture2D* (src = sceneTex offscreen scene, dst =
    // backbuffer)
    // reset: timeline break like scene/size switch (the plugin should
    // reset temporal accumulation history)
    // Pass nullptr to unregister.
    void (*register_upscaler)(FccUpscaleFn upscale);

    // ---- v40: Input state queries (#10830, append-only) ----
    // Whether a keyboard key is currently down. glfwKey: GLFW key code
    // (same key space as events key events/key_code()). Authoritative
    // source = host WndProc-driven state (cleared on focus loss, synced
    // with injected keys). Any thread may call (read tolerates one stale
    // frame).
    bool (*key_down)(int glfwKey);
    // Whether a mouse button is currently down. Button encoding matches
    // events mouse events: 0=left 1=middle 2=right. Source =
    // GetAsyncKeyState system level (same source as host drag
    // detection). Any thread may call.
    bool (*mouse_down)(int button);

    // ---- v41: i18n custom language registration (#2400, append-only) ----
    // Register a custom language (code + display name) into the optional
    // list (selectable in the settings panel), combined with v14
    // add_translation to fill in translations. Protected by the host i18n
    // mutex; any thread may call.
    void (*add_language)(const char* code, const char* name);
    // Read a language config json from any path and merge it into the
    // runtime table (merged items = runtime-registration grade: overwrite
    // existing; official res/i18n lazy loads must not be overwritten).
    // json shapes: single language
    // {"name"?:..,"translations":{...}} (lang_code required then) /
    // {"languages":{code:{name,translations}}} / dumpAll{code:{...}}.
    // Returns true when >= 1 entry merged. Any thread may call.
    bool (*load_language_file_json)(const char* path_utf8, const char* lang_code);
    // Currently available languages JSON:
    // [{"code":..,"name":..(display name, empty=code)},...]
    // Static buffer — valid until the next call (same rule as
    // get_language).
    const char* (*list_languages_json)();
    // Switch the current UI language to a registered code (exact same
    // semantics as the settings panel language radio: apply + persist to
    // fcc.json; executed on the main thread internally. #2624:
    // language.json is obsolete).
    bool (*set_language)(const char* code);

    // ---- v42: Submenus + file list sorting (#12470, append-only) ----
    // Submenu inside a popup menu (must be used pairwise within the scope
    // where ui_begin_popup* returned true: render child items after
    // ui_begin_menu returns true, then call ui_end_menu).
    bool (*ui_begin_menu)(const char* label, bool enabled);
    void (*ui_end_menu)();
    // Re-sort the current file list by mode, keeping the current item
    // anchored (new index of the same file):
    // mode 0=name (Explorer natural order) 1=time (mtime) 2=type
    // (extension) 3=size (bytes); non-zero ascending = ascending order.
    // The list's physical order is the proximity order for the filmstrip/
    // image prefetch/video prefetch — after re-sorting all neighbor
    // decisions follow automatically. Must be called on the main thread
    // (inside an ImGui frame).
    void (*sort_file_list)(int mode, int ascending);
    // Query the current file list sort spec (for menu check states).
    void (*get_file_sort_spec)(int* outMode, int* outAscending);

    // ---- v43: Vector checkmark right of the last submitted item (#12470
    // follow-up, append-only) ----
    // Draw an ImGui native vector checkmark to the right of the most
    // recently submitted menu item / control rect (same RenderCheckMark
    // drawing as MenuItem selected — pure vector, depends on no font
    // glyph, renders identically in every language font environment).
    // Must be called immediately after submitting items like
    // ui_menu_item (inside an ImGui frame).
    void (*ui_draw_item_checkmark)();

    // ---- v44: Shift modifier state (#12488 wheel zoom 1px step, append-only) ----
    // Whether the Shift key is currently down (same source as
    // ui_key_ctrl: ImGui IO key state). Needed for fine stepping of
    // plugin UI wheels (e.g. preview-strip thumbnails zooming by 1
    // pixel). Must be called inside an ImGui frame.
    bool (*ui_key_shift)();

    // ---- v45: Main window handle (#2665 wid video window integration,
    // append-only) ----
    // Returns the fcc main window HWND (the anchor for the video wid
    // window's position sync / z-order / input forwarding).
    // Returns nullptr on non-Windows platforms.
    void* (*get_main_hwnd)();

    // ---- v46: Node/Entity engine channel (refine-plan P0, append-only) ----
    // Engine-generic JSON RPC (engine bootstrap details in the
    // engine/engine_rpc.h op protocol comments):
    //   op: classes/create/find/info/get/set/list_props/list_signals/emit/
    //       on/off/poll_events/destroy/rename/tree/stats
    // Returns a static thread_local buffer JSON string (copy immediately);
    // failure {"error":..}.
    // Any thread may call: routed to the main thread via mainThreadSync
    // internally (the Node tree is main-thread-only access — a hard red
    // line, refine-plan §3.5).
    const char* (*engine_rpc)(const char* op, const char* jsonArgs);

    // ---- v47: Thumbnail revision query (#2797 preview strip live refresh,
    // append-only) ----
    // Returns the readySeq of path's current in-memory cache entry (>0 =
    // a new generation of pixels is ready to fetch), 0 = no ready entry
    // (poll_thumbnail is one-shot: the in-memory entry is deleted once
    // taken; after regeneration and publish the entry revives and the seq
    // advances). The Lua preview strip low-frequency queries entries
    // already shown (state=ready); seq>0 -> release the old texture and
    // re-request+poll = the preview strip refreshes live after
    // rotation/effects/cover updates. Any thread may call (locked
    // internally).
    uint64_t (*thumbnail_revision)(const char* path);

    // ---- v48: Plugin format system default association (#2940,
    // append-only) ----
    // A plugin declares "set ext as the system default open-with program":
    // the core internally walks the exact same chain as the settings-page
    // checkbox (ProgID key tree -> .ext default value ->
    // UserChoice/UserChoiceLatest+Hash -> OpenWithProgids -> closed-loop
    // authoritative recheck), identical to manual checking. ext with or
    // without the dot works (e.g. ".heic"). Gating is core-side (the
    // plugin needs zero config knowledge):
    //   1) skipped when the Settings "File association -> Auto" master
    //      switch (association.auto_associate) is off;
    //   2) never re-associated automatically once the user explicitly
    //      unchecked that extension in settings (respect user intent);
    //   3) idempotent skip when fcc is already the default (no UserChoice
    //      rewrite, avoiding pointless races).
    // Returns: 0=failed/empty arg (always 0 on non-Windows) 1=newly set
    // as default this call 2=already fcc default (idempotent) 3=skipped
    // ("Auto" off or user previously unchecked).
    // Plugin loading must not depend on this result (failure only logs,
    // never blocks). Any thread may call (serialized internally).
    int (*register_system_association)(const char* ext);

    // ---- v49: Viewer entries snapshot (#2923 multi-page format preview
    // strip, append-only) ----
    // Returns a JSON snapshot of the current viewer list (static
    // thread_local buffer, copy immediately):
    //   {"count":N,"current":I,"entries":[{"src":"D:\\x\\a.pdf#p3","page":3},...]}
    // Multi-page plugin-format files are already expanded into per-page
    // virtual entries (src contains the "#pN" page key, page = page
    // number, plain entries have page=-1). Any thread may call (routed
    // to the main thread via mainThreadSync internally; entry changes
    // all happen on the main thread).
    const char* (*get_viewer_entries)();

    // ---- v50: Drag gesture state programmatic injection (#2946 drag
    // flicker forensics, append-only) ----
    // Debug/automation test channel: directly sets g_viewer.isDragging
    // (rendering/region/present queue walk the real drag gesture path —
    // updateWindowHitRegion full-screen region during gesture /
    // dx11SetInteractiveDrag present queue shrink / quick-exit exemption,
    // the full chain). Real drags are driven by the physical
    // GetAsyncKeyState level; automated tests cannot synthesize physical
    // keys — this hook fills that gap. Any thread may call (direct
    // write, same pattern as viewer_set_offset).
    void (*viewer_set_dragging)(bool active);

    // ---- v52: Synthetic drag cursor injection (#2946 round-2 forensics,
    // append-only) ----
    // The render-stage drag position instantaneous recompute (#2703)
    // reads the physical GetCursorPos — a synthetic drag's offset would
    // be re-anchored to the stationary cursor every frame. After
    // activating the injected position, that recompute reads the
    // injected coordinates instead (offset = dragOffX + injected cursor
    // - dragStartX, same formula as a real drag);
    // the activation edge (active && isDragging) initializes
    // dragStart/dragOff (equivalent to a press edge).
    // Usage: viewer_inject_cursor(x,y,true) to open -> set_dragging(true)
    // -> high-frequency viewer_inject_cursor(x,y,true) to update the
    // trajectory (every <0.5s paired with set_dragging(true) to fend off
    // the watchdog) -> end with set_dragging(false) +
    // inject_cursor(0,0,false). Main-thread semantics only (consumed by
    // the render thread).
    void (*viewer_inject_cursor)(float x, float y, bool active);

    // ---- v53: RPC synthetic drag three-edge sequence (#2946 round-2
    // forensics, append-only) ----
    // With the keyboard/mouse ban the physical cursor cannot be moved:
    // v50/v52 only cover the render-stage recompute; the input side
    // (input_handler processMouse press/move edges + breakDisplayMode)
    // was never exercised. This group of hooks queues the requests; the
    // main thread consumes them every frame and calls the **same
    // implementation** as real input (fccDragBeginAt/fccDragMoveTo) —
    // the full chain (render recompute/region/present) is equivalent to
    // a real drag.
    // Usage: viewer_drag_press(x,y) -> high-frequency
    // viewer_drag_move(x,y) (the trajectory is the cursor) ->
    // viewer_drag_release(). Coordinates = physical screen pixels (same
    // space as GetCursorPos).
    void (*viewer_drag_press)(double x, double y);
    void (*viewer_drag_move)(double x, double y);
    void (*viewer_drag_release)(void);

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
    // #9640 two-phase init (tail-appended, ABI-consistent within the same
    // package build): mpv_initialize can take 18~30s under heavy GPU load;
    // the original single-phase init ran synchronously on the main thread
    // -> tryCompletePendingVideo froze on a single frame -> window busy.
    // begin (main thread, fast) + core on background + finish (main
    // thread, fast). Nullable (the caller falls back to synchronous init
    // on old paths / when unsupported).
    bool   (*init_begin)(void* handle, bool useDx11);
    bool   (*init_core_done)(void* handle);
    bool   (*init_core_failed)(void* handle);
    bool   (*init_finish)(void* handle);
    // #9640: load pending while rc is in progress (the loadfile command
    // was blocked by rc_create's mpv internal lock; the pending load is
    // re-issued by the main thread's tryCompletePendingVideo polling
    // after rc completes)
    bool   (*has_pending_load)(void* handle);
    void   (*flush_pending_load)(void* handle);
    // #9640 follow-up: pending path validation and expiry discard —
    // before re-issuing, verify the pending path is still the current
    // file; discard if the user has switched away (re-issuing an old file
    // = wrong-frame flicker). Nullable (old tables treated as always
    // matching).
    bool   (*pending_load_matches)(void* handle, const char* path);
    void   (*drop_pending_load)(void* handle);
    // (#2635) Load request in flight (accepted, no first frame yet) — the
    // host's concurrent thumbnail scheduling distinguishes "main media
    // loading (yield)" from "no main media (CLI --gen-thumb / image view
    // mode, full speed)". Nullable (old tables fall back to false =
    // treated as no load; prefer full speed over deadlock).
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
    // Generic edit provider protocol (any plugin format benefits; the
    // host keeps zero plugin-format knowledge):
    // the host's edit entry asks for an "editable project" for
    // non-native formats; the plugin produces a .fcc project file path;
    // the host natively edits that project; after saving, the host calls
    // save_back_to_source per the project metadata's fcc_edit_source key
    // to write the edit result back to the original source file.
    // Return value lifetime: make_edit_project returns a static buffer
    // (the host copies immediately), NULL = not supported
    const char* (*make_edit_project)(const char* source_path);
    // source_path: the original source file (the value of the project
    // metadata's fcc_edit_source)
    // project_path: the edited .fcc project path (the plugin reads all
    // write-back parameters from the project)
    // Returns 1=success 0=failure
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
