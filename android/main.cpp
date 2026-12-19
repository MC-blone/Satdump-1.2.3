#include <unistd.h>
#include <android/log.h>
#include <android/asset_manager.h>
#include "backend.h"
#include "main_ui.h"
#include "logger.h"
#include "init.h"
#include "loader/loader.h"
#include "imgui/imgui_internal.h"
#include <algorithm>
#include <string>

// Data
EGLDisplay g_EglDisplay = EGL_NO_DISPLAY;
EGLSurface g_EglSurface = EGL_NO_SURFACE;
static EGLContext g_EglContext = EGL_NO_CONTEXT;
static bool g_Initialized = false;
static char g_LogTag[] = "SatDump";
extern struct android_app *g_App;
extern std::string android_plugins_dir;
bool was_init = false;

// Keep these values in sync with MainActivity.kt.
enum AndroidInputCode : int
{
    ANDROID_INPUT_BACKSPACE = -1,
    ANDROID_INPUT_DELETE = -2,
    ANDROID_INPUT_LEFT = -3,
    ANDROID_INPUT_RIGHT = -4,
    ANDROID_INPUT_UP = -5,
    ANDROID_INPUT_DOWN = -6,
    ANDROID_INPUT_HOME = -7,
    ANDROID_INPUT_END = -8,
    ANDROID_INPUT_ENTER = -9,
    ANDROID_INPUT_TAB = -10,
    ANDROID_INPUT_SELECT_ALL = -20,
    ANDROID_INPUT_COPY = -21,
    ANDROID_INPUT_CUT = -22,
    ANDROID_INPUT_PASTE = -23,
    ANDROID_INPUT_UNDO = -24,
    ANDROID_INPUT_REDO = -25,
    ANDROID_INPUT_SET_SELECTION = -26
};

// Forward declarations of helper functions
static int ShowSoftKeyboardInput();
static int HideSoftKeyboardInput();
static int PollUnicodeChars();
static int GetAssetData(const char *filename, void **out_data);
static const char *AndroidGetClipboardText(void *user_data);
static void AndroidSetClipboardText(void *user_data, const char *text);
static void UpdateImGuiInputStateCache();
void bindImageTextureFunctions();

void init(struct android_app *app)
{
    setenv("LIBUSB_ANDROID_JVM_PTR", std::to_string((size_t)app).c_str(), true);

    if (g_Initialized)
        return;

    g_App = app;
    ANativeWindow_acquire(g_App->window);

    // Initialize EGL
    // This is mostly boilerplate code for EGL...
    {
        g_EglDisplay = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        if (g_EglDisplay == EGL_NO_DISPLAY)
            __android_log_print(ANDROID_LOG_ERROR, g_LogTag, "%s", "eglGetDisplay(EGL_DEFAULT_DISPLAY) returned EGL_NO_DISPLAY");

        if (eglInitialize(g_EglDisplay, 0, 0) != EGL_TRUE)
            __android_log_print(ANDROID_LOG_ERROR, g_LogTag, "%s", "eglInitialize() returned with an error");

        const EGLint egl_attributes[] = {EGL_BLUE_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_RED_SIZE, 8, EGL_DEPTH_SIZE, 24, EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_NONE};
        EGLint num_configs = 0;
        if (eglChooseConfig(g_EglDisplay, egl_attributes, nullptr, 0, &num_configs) != EGL_TRUE)
            __android_log_print(ANDROID_LOG_ERROR, g_LogTag, "%s", "eglChooseConfig() returned with an error");
        if (num_configs == 0)
            __android_log_print(ANDROID_LOG_ERROR, g_LogTag, "%s", "eglChooseConfig() returned 0 matching config");

        // Get the first matching config
        EGLConfig egl_config;
        eglChooseConfig(g_EglDisplay, egl_attributes, &egl_config, 1, &num_configs);
        EGLint egl_format;
        eglGetConfigAttrib(g_EglDisplay, egl_config, EGL_NATIVE_VISUAL_ID, &egl_format);
        ANativeWindow_setBuffersGeometry(g_App->window, 0, 0, egl_format);

        const EGLint egl_context_attributes[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
        g_EglContext = eglCreateContext(g_EglDisplay, egl_config, EGL_NO_CONTEXT, egl_context_attributes);

        if (g_EglContext == EGL_NO_CONTEXT)
            __android_log_print(ANDROID_LOG_ERROR, g_LogTag, "%s", "eglCreateContext() returned EGL_NO_CONTEXT");

        g_EglSurface = eglCreateWindowSurface(g_EglDisplay, egl_config, g_App->window, NULL);
        eglMakeCurrent(g_EglDisplay, g_EglSurface, g_EglSurface, g_EglContext);
    }

    if (!was_init)
    {
        // Setup Dear ImGui context
        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGuiIO &io = ImGui::GetIO();

        // Disable loading/saving of .ini file from disk.
        io.IniFilename = NULL;

        // Use the Android system clipboard for copy/paste, including the soft keyboard.
        io.GetClipboardTextFn = AndroidGetClipboardText;
        io.SetClipboardTextFn = AndroidSetClipboardText;
        io.ClipboardUserData = nullptr;
    }

    // Setup Platform/Renderer backends
    ImGui_ImplAndroid_Init(g_App->window);
    ImGui_ImplOpenGL3_Init("#version 300 es");

    if (!was_init)
    {
        initLogger();
        style::setFonts(backend::device_scale);
        HideSoftKeyboardInput();
        eglSwapInterval(g_EglDisplay, 0);
        std::shared_ptr<satdump::LoadingScreenSink> loading_screen_sink = std::make_shared<satdump::LoadingScreenSink>();
        logger->add_sink(loading_screen_sink);

        satdump::tle_do_update_on_init = false;
        satdump::initSatdump();
        satdump::initMainUI();

        // Shut down loading screen
        logger->del_sink(loading_screen_sink);
        loading_screen_sink.reset();

        // Set font again to adjust for DPI
        eglSwapInterval(g_EglDisplay, 1);

        // TLE
        satdump::ui_thread_pool.push([&](int) { satdump::autoUpdateTLE(satdump::user_path + "/satdump_tles.txt"); });

        was_init = true;
    }
    else
        HideSoftKeyboardInput();

    g_Initialized = true;
}

void tick()
{
    ImGuiIO& io = ImGui::GetIO();
    if (g_EglDisplay == EGL_NO_DISPLAY)
        return;

    // ★ 核心修复 1：只在需要输入文字时才调用 JNI，彻底消除每帧的 JNI 开销
    if (io.WantTextInput)
    {
        PollUnicodeChars();
    }

    // Open on-screen (soft) input if requested by Dear ImGui
    static bool WantTextInputLast = false;
    if (io.WantTextInput && !WantTextInputLast)
        ShowSoftKeyboardInput();
    if (!io.WantTextInput && WantTextInputLast)
        HideSoftKeyboardInput();
    WantTextInputLast = io.WantTextInput;

    // Rendering
    satdump::renderMainUI();

    // Expose the current ImGui InputText state to the Android InputConnection.
    UpdateImGuiInputStateCache();
}

void shutdown()
{
    if (!g_Initialized)
        return;

    // Cleanup
    ImGui_ImplOpenGL3_Shutdown();
    ImGui_ImplAndroid_Shutdown();
    // ImGui::DestroyContext();

    if (g_EglDisplay != EGL_NO_DISPLAY)
    {
        eglMakeCurrent(g_EglDisplay, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);

        if (g_EglContext != EGL_NO_CONTEXT)
            eglDestroyContext(g_EglDisplay, g_EglContext);

        if (g_EglSurface != EGL_NO_SURFACE)
            eglDestroySurface(g_EglDisplay, g_EglSurface);

        eglTerminate(g_EglDisplay);
    }

    g_EglDisplay = EGL_NO_DISPLAY;
    g_EglContext = EGL_NO_CONTEXT;
    g_EglSurface = EGL_NO_SURFACE;
    ANativeWindow_release(g_App->window);

    g_Initialized = false;
}

static void handleAppCmd(struct android_app *app, int32_t appCmd)
{
    switch (appCmd)
    {
    case APP_CMD_INIT_WINDOW:
        init(app);
        break;
    case APP_CMD_TERM_WINDOW:
    case APP_CMD_PAUSE:
        shutdown();
        break;
    case APP_CMD_SAVE_STATE:
        satdump::recorder_app->save_settings();
        satdump::viewer_app->save_settings();
        satdump::config::saveUserConfig();
        break;
    }
}

static int32_t handleInputEvent(struct android_app *app, AInputEvent *inputEvent)
{
    return ImGui_ImplAndroid_HandleInputEvent(inputEvent);
}

std::string getAppFilesDir(struct android_app *app)
{
    JavaVM *java_vm = app->activity->vm;
    JNIEnv *java_env = NULL;

    jint jni_return = java_vm->GetEnv((void **)&java_env, JNI_VERSION_1_6);
    if (jni_return == JNI_ERR)
        throw std::runtime_error("Could not get JNI environement");

    jni_return = java_vm->AttachCurrentThread(&java_env, NULL);
    if (jni_return != JNI_OK)
        throw std::runtime_error("Could not attach to thread");

    jclass native_activity_clazz = java_env->GetObjectClass(app->activity->clazz);
    if (native_activity_clazz == NULL)
        throw std::runtime_error("Could not get MainActivity class");

    jmethodID method_id = java_env->GetMethodID(native_activity_clazz, "getAppDir", "()Ljava/lang/String;");
    if (method_id == NULL)
        throw std::runtime_error("Could not get methode ID");

    jstring jstr = (jstring)java_env->CallObjectMethod(app->activity->clazz, method_id);

    const char *_str = java_env->GetStringUTFChars(jstr, NULL);
    std::string str(_str);
    java_env->ReleaseStringUTFChars(jstr, _str);

    jni_return = java_vm->DetachCurrentThread();
    if (jni_return != JNI_OK)
        throw std::runtime_error("Could not detach from thread");

    return str;
}

std::string getPluginsDir(struct android_app *app)
{
    JavaVM *java_vm = app->activity->vm;
    JNIEnv *java_env = NULL;

    jint jni_return = java_vm->GetEnv((void **)&java_env, JNI_VERSION_1_6);
    if (jni_return == JNI_ERR)
        throw std::runtime_error("Could not get JNI environement");

    jni_return = java_vm->AttachCurrentThread(&java_env, NULL);
    if (jni_return != JNI_OK)
        throw std::runtime_error("Could not attach to thread");

    jclass native_activity_clazz = java_env->GetObjectClass(app->activity->clazz);
    if (native_activity_clazz == NULL)
        throw std::runtime_error("Could not get MainActivity class");

    jmethodID method_id = java_env->GetMethodID(native_activity_clazz, "get_plugins_directory", "()Ljava/lang/String;");
    if (method_id == NULL)
        throw std::runtime_error("Could not get methode ID");

    jstring jstr = (jstring)java_env->CallObjectMethod(app->activity->clazz, method_id);

    const char *_str = java_env->GetStringUTFChars(jstr, NULL);
    std::string str(_str);
    java_env->ReleaseStringUTFChars(jstr, _str);

    jni_return = java_vm->DetachCurrentThread();
    if (jni_return != JNI_OK)
        throw std::runtime_error("Could not detach from thread");

    return str;
}

void android_main(struct android_app *app)
{
    g_App = app;
    bindImageTextureFunctions();
    bindBackendFunctions();

    std::string path = getAppFilesDir(app);
    android_plugins_dir = getPluginsDir(app);
    chdir(path.c_str());

    app->onAppCmd = handleAppCmd;
    app->onInputEvent = handleInputEvent;

    while (true)
    {
        int out_events;
        struct android_poll_source *out_data;

        // ★ 核心修复 2：把超时时间从 0 改成 10 毫秒，防止主循环死循环空转吃满 CPU
        // 如果应用未初始化（比如切到后台），保持 -1 阻塞等待唤醒
        int timeout = g_Initialized ? 10 : -1;
        
        while (ALooper_pollAll(timeout, NULL, &out_events, (void **)&out_data) >= 0)
        {
            // Process one event
            if (out_data != NULL)
                out_data->process(app, out_data);

            // Exit the app by returning from within the infinite loop
            if (app->destroyRequested != 0)
            {
                if (!g_Initialized)
                    shutdown();

                return;
            }
            
            // 如果有事件堆积，将 timeout 设为 0，快速清空事件队列
            timeout = 0; 
        }

        // ★ 核心修复 3：只有在窗口初始化后，才进行渲染更新
        if (g_Initialized)
        {
            tick();
        }
    }
}

// Unfortunately, there is no way to show the on-screen input from native code.
// Therefore, we call ShowSoftKeyboardInput() of the main activity implemented in MainActivity.kt via JNI.
static int ShowSoftKeyboardInput()
{
    JavaVM *java_vm = g_App->activity->vm;
    JNIEnv *java_env = NULL;

    jint jni_return = java_vm->GetEnv((void **)&java_env, JNI_VERSION_1_6);
    if (jni_return == JNI_ERR)
        return -1;

    jni_return = java_vm->AttachCurrentThread(&java_env, NULL);
    if (jni_return != JNI_OK)
        return -2;

    jclass native_activity_clazz = java_env->GetObjectClass(g_App->activity->clazz);
    if (native_activity_clazz == NULL)
        return -3;

    jmethodID method_id = java_env->GetMethodID(native_activity_clazz, "showSoftInput", "()V");
    if (method_id == NULL)
        return -4;

    java_env->CallVoidMethod(g_App->activity->clazz, method_id);

    jni_return = java_vm->DetachCurrentThread();
    if (jni_return != JNI_OK)
        return -5;

    return 0;
}

static int HideSoftKeyboardInput()
{
    JavaVM *java_vm = g_App->activity->vm;
    JNIEnv *java_env = NULL;

    jint jni_return = java_vm->GetEnv((void **)&java_env, JNI_VERSION_1_6);
    if (jni_return == JNI_ERR)
        return -1;

    jni_return = java_vm->AttachCurrentThread(&java_env, NULL);
    if (jni_return != JNI_OK)
        return -2;

    jclass native_activity_clazz = java_env->GetObjectClass(g_App->activity->clazz);
    if (native_activity_clazz == NULL)
        return -3;

    jmethodID method_id = java_env->GetMethodID(native_activity_clazz, "hideSoftInput", "()V");
    if (method_id == NULL)
        return -4;

    java_env->CallVoidMethod(g_App->activity->clazz, method_id);

    jni_return = java_vm->DetachCurrentThread();
    if (jni_return != JNI_OK)
        return -5;

    return 0;
}

// Unfortunately, the native KeyEvent implementation has no getUnicodeChar() function.
// Therefore, we implement the processing of KeyEvents in MainActivity.kt and poll
// the resulting Unicode characters / edit commands here via JNI.
static bool AttachJavaEnv(JavaVM *vm, JNIEnv **env, bool *attached)
{
    *attached = false;
    if (vm == nullptr)
        return false;

    jint ret = vm->GetEnv((void **)env, JNI_VERSION_1_6);
    if (ret == JNI_OK)
        return true;
    if (ret != JNI_EDETACHED)
        return false;

    if (vm->AttachCurrentThread(env, NULL) != JNI_OK)
        return false;

    *attached = true;
    return true;
}

static const char *AndroidGetClipboardText(void *user_data)
{
    (void)user_data;
    static std::string clipboard_text;
    clipboard_text.clear();

    if (!g_App || !g_App->activity)
        return clipboard_text.c_str();

    JavaVM *vm = g_App->activity->vm;
    JNIEnv *env = nullptr;
    bool attached = false;
    if (!AttachJavaEnv(vm, &env, &attached))
        return clipboard_text.c_str();

    jclass activity_class = env->GetObjectClass(g_App->activity->clazz);
    if (activity_class != nullptr)
    {
        jmethodID method_id = env->GetMethodID(activity_class, "getClipboardText", "()Ljava/lang/String;");
        if (method_id != nullptr)
        {
            jstring clipboard = (jstring)env->CallObjectMethod(g_App->activity->clazz, method_id);
            if (clipboard != nullptr)
            {
                const char *chars = env->GetStringUTFChars(clipboard, nullptr);
                if (chars != nullptr)
                {
                    clipboard_text = chars;
                    env->ReleaseStringUTFChars(clipboard, chars);
                }
                env->DeleteLocalRef(clipboard);
            }
        }
        env->DeleteLocalRef(activity_class);
    }

    if (attached)
        vm->DetachCurrentThread();

    return clipboard_text.c_str();
}

static void AndroidSetClipboardText(void *user_data, const char *text)
{
    (void)user_data;
    if (!g_App || !g_App->activity || text == nullptr)
        return;

    JavaVM *vm = g_App->activity->vm;
    JNIEnv *env = nullptr;
    bool attached = false;
    if (!AttachJavaEnv(vm, &env, &attached))
        return;

    jclass activity_class = env->GetObjectClass(g_App->activity->clazz);
    if (activity_class != nullptr)
    {
        jmethodID method_id = env->GetMethodID(activity_class, "setClipboardText", "(Ljava/lang/String;)V");
        if (method_id != nullptr)
        {
            jstring clipboard = env->NewStringUTF(text);
            if (clipboard != nullptr)
            {
                env->CallVoidMethod(g_App->activity->clazz, method_id, clipboard);
                env->DeleteLocalRef(clipboard);
            }
        }
        env->DeleteLocalRef(activity_class);
    }

    if (attached)
        vm->DetachCurrentThread();
}

static ImGuiInputTextState *GetActiveInputTextState()
{
    ImGuiID active_id = ImGui::GetActiveID();
    if (active_id == 0)
        return nullptr;
    return ImGui::GetInputTextState(active_id);
}

static void CopyInputToClipboard(bool cut)
{
    ImGuiInputTextState *state = GetActiveInputTextState();
    if (state == nullptr || state->TextW.Data == nullptr)
        return;

    const bool has_selection = state->HasSelection();
    int start = has_selection ? std::min(state->Stb.select_start, state->Stb.select_end) : 0;
    int end = has_selection ? std::max(state->Stb.select_start, state->Stb.select_end) : state->CurLenW;

    int utf8_size = ImTextCountUtf8BytesFromStr(state->TextW.Data + start, state->TextW.Data + end) + 1;
    std::string utf8((size_t)utf8_size, '\0');
    ImTextStrToUtf8(utf8.data(), utf8_size, state->TextW.Data + start, state->TextW.Data + end);
    ImGui::SetClipboardText(utf8.c_str());

    if (cut)
    {
        if (!has_selection)
            state->SelectAll();
        // STB_TEXTEDIT_K_DELETE (same value used by imgui_widgets.cpp)
        state->OnKeyPressed(0x200008);
    }
}

static void PasteClipboardToInput()
{
    const char *clipboard = ImGui::GetClipboardText();
    if (clipboard == nullptr)
        return;

    ImGuiIO &io = ImGui::GetIO();
    const char *s = clipboard;
    while (*s)
    {
        unsigned int c = 0;
        int consumed = ImTextCharFromUtf8(&c, s, nullptr);
        if (consumed <= 0)
            break;
        s += consumed;
        if (c != 0)
            io.AddInputCharacter(c);
    }
}

static void SetInputSelection(int start, int end)
{
    ImGuiInputTextState *state = GetActiveInputTextState();
    if (state == nullptr)
        return;

    start = std::max(0, std::min(start, state->CurLenW));
    end = std::max(0, std::min(end, state->CurLenW));
    state->Stb.select_start = start;
    state->Stb.select_end = end;
    state->Stb.cursor = end;
    state->CursorFollow = true;
    state->CursorAnimReset();
}

static void SendInputKeyPress(ImGuiIO &io, ImGuiKey key)
{
    io.AddKeyEvent(key, true);
    io.AddKeyEvent(key, false);
}

static void HandleInputCommand(int code, ImGuiIO &io)
{
    switch (code)
    {
    case ANDROID_INPUT_BACKSPACE:
        SendInputKeyPress(io, ImGuiKey_Backspace);
        break;
    case ANDROID_INPUT_DELETE:
        SendInputKeyPress(io, ImGuiKey_Delete);
        break;
    case ANDROID_INPUT_LEFT:
        SendInputKeyPress(io, ImGuiKey_LeftArrow);
        break;
    case ANDROID_INPUT_RIGHT:
        SendInputKeyPress(io, ImGuiKey_RightArrow);
        break;
    case ANDROID_INPUT_UP:
        SendInputKeyPress(io, ImGuiKey_UpArrow);
        break;
    case ANDROID_INPUT_DOWN:
        SendInputKeyPress(io, ImGuiKey_DownArrow);
        break;
    case ANDROID_INPUT_HOME:
        SendInputKeyPress(io, ImGuiKey_Home);
        break;
    case ANDROID_INPUT_END:
        SendInputKeyPress(io, ImGuiKey_End);
        break;
    case ANDROID_INPUT_ENTER:
        SendInputKeyPress(io, ImGuiKey_Enter);
        break;
    case ANDROID_INPUT_TAB:
        io.AddInputCharacter('\t');
        break;
    case ANDROID_INPUT_SELECT_ALL:
    {
        ImGuiInputTextState *state = GetActiveInputTextState();
        if (state != nullptr)
        {
            state->SelectAll();
            state->CursorFollow = true;
            state->CursorAnimReset();
        }
        break;
    }
    case ANDROID_INPUT_COPY:
        CopyInputToClipboard(false);
        break;
    case ANDROID_INPUT_CUT:
        CopyInputToClipboard(true);
        break;
    case ANDROID_INPUT_PASTE:
        PasteClipboardToInput();
        break;
    case ANDROID_INPUT_UNDO:
    {
        ImGuiInputTextState *state = GetActiveInputTextState();
        if (state != nullptr)
        {
            // STB_TEXTEDIT_K_UNDO
            state->OnKeyPressed(0x20000A);
            state->ClearSelection();
        }
        break;
    }
    case ANDROID_INPUT_REDO:
    {
        ImGuiInputTextState *state = GetActiveInputTextState();
        if (state != nullptr)
        {
            // STB_TEXTEDIT_K_REDO
            state->OnKeyPressed(0x20000B);
            state->ClearSelection();
        }
        break;
    }
    default:
        break;
    }
}

static void CallUpdateImGuiInputState(const ImWchar *text, int text_length, int selection_start, int selection_end, int cursor)
{
    if (!g_App || !g_App->activity)
        return;

    JavaVM *vm = g_App->activity->vm;
    JNIEnv *env = nullptr;
    bool attached = false;
    if (!AttachJavaEnv(vm, &env, &attached))
        return;

    jclass activity_class = env->GetObjectClass(g_App->activity->clazz);
    if (activity_class != nullptr)
    {
        jmethodID method_id = env->GetMethodID(activity_class, "updateImGuiInputState", "(Ljava/lang/String;III)V");
        if (method_id != nullptr)
        {
            jstring jtext = nullptr;
            if (text != nullptr && text_length > 0)
                jtext = env->NewString(reinterpret_cast<const jchar *>(text), text_length);
            else
                jtext = env->NewStringUTF("");
            if (jtext != nullptr)
            {
                env->CallVoidMethod(g_App->activity->clazz, method_id, jtext, selection_start, selection_end, cursor);
                env->DeleteLocalRef(jtext);
            }
        }
        env->DeleteLocalRef(activity_class);
    }

    if (attached)
        vm->DetachCurrentThread();
}

static void UpdateImGuiInputStateCache()
{
    static bool was_active = false;
    static ImGuiID last_id = 0;
    static int last_length = -1;
    static int last_cursor = -1;
    static int last_select_start = -1;
    static int last_select_end = -1;

    ImGuiInputTextState *state = GetActiveInputTextState();
    if (state == nullptr)
    {
        if (was_active)
        {
            CallUpdateImGuiInputState(nullptr, 0, 0, 0, 0);
            was_active = false;
            last_id = 0;
            last_length = -1;
            last_cursor = -1;
            last_select_start = -1;
            last_select_end = -1;
        }
        return;
    }

    bool changed = !was_active || last_id != state->ID || state->Edited ||
                   last_length != state->CurLenW || last_cursor != state->Stb.cursor ||
                   last_select_start != state->Stb.select_start || last_select_end != state->Stb.select_end;
    if (!changed)
        return;

    CallUpdateImGuiInputState(state->TextW.Data, state->CurLenW, state->Stb.select_start, state->Stb.select_end, state->Stb.cursor);
    was_active = true;
    last_id = state->ID;
    last_length = state->CurLenW;
    last_cursor = state->Stb.cursor;
    last_select_start = state->Stb.select_start;
    last_select_end = state->Stb.select_end;
}

static int PollUnicodeChars()
{
    JavaVM *java_vm = g_App->activity->vm;
    JNIEnv *java_env = NULL;

    jint jni_return = java_vm->GetEnv((void **)&java_env, JNI_VERSION_1_6);
    if (jni_return == JNI_ERR)
        return -1;

    jni_return = java_vm->AttachCurrentThread(&java_env, NULL);
    if (jni_return != JNI_OK)
        return -2;

    jclass native_activity_clazz = java_env->GetObjectClass(g_App->activity->clazz);
    if (native_activity_clazz == NULL)
        return -3;

    jmethodID method_id = java_env->GetMethodID(native_activity_clazz, "pollUnicodeChar", "()I");
    if (method_id == NULL)
        return -4;

    // Send the actual characters / commands to Dear ImGui
    ImGuiIO &io = ImGui::GetIO();
    jint unicode_character;
    while ((unicode_character = java_env->CallIntMethod(g_App->activity->clazz, method_id)) != 0)
    {
        if (unicode_character > 0)
        {
            io.AddInputCharacter((unsigned int)unicode_character);
        }
        else if (unicode_character == ANDROID_INPUT_SET_SELECTION)
        {
            jint start = java_env->CallIntMethod(g_App->activity->clazz, method_id);
            jint end = java_env->CallIntMethod(g_App->activity->clazz, method_id);
            SetInputSelection((int)start, (int)end);
        }
        else
        {
            HandleInputCommand((int)unicode_character, io);
        }
    }

    jni_return = java_vm->DetachCurrentThread();
    if (jni_return != JNI_OK)
        return -5;

    return 0;
}

// Helper to retrieve data placed into the assets/ directory (android/app/src/main/assets)
static int GetAssetData(const char *filename, void **outData)
{
    int num_bytes = 0;
    AAsset *asset_descriptor = AAssetManager_open(g_App->activity->assetManager, filename, AASSET_MODE_BUFFER);
    if (asset_descriptor)
    {
        num_bytes = AAsset_getLength(asset_descriptor);
        *outData = IM_ALLOC(num_bytes);
        int64_t num_bytes_read = AAsset_read(asset_descriptor, *outData, num_bytes);
        AAsset_close(asset_descriptor);
        IM_ASSERT(num_bytes_read == num_bytes);
    }
    return num_bytes;
}