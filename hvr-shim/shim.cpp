// OpenXR translation layer: replaces the libopenxr_loader.so of the Thru3D APK (Godot 4.7) and forwards to Huawei's
// OpenXR 1.0.3 loader (libopenxr_loader_hvr.so), working around the runtime's quirks. Derived from the Steam Link
// shim in F:/HuaweiVR-SteamVR/hvr-shim; the quirks are described in alvr-openxr-v20/wiki/Huawei-VR-Porting-Notes.md.
#define XR_USE_PLATFORM_ANDROID
#define XR_USE_GRAPHICS_API_OPENGL_ES
#define XR_USE_TIMESPEC
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl32.h>
#include <GLES2/gl2ext.h>
#include <android/asset_manager_jni.h>
#include <android/log.h>
#include <android/native_window_jni.h>
#include <dlfcn.h>
#include <jni.h>
#include <link.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#include <openxr/openxr.h>
#include <openxr/openxr_platform.h>
#include "depth.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

// What the app is told to render per eye, and the size of the image per eye that Huawei gets.
constexpr uint32_t kAppEyeSize = 1152;
constexpr int32_t kEyeSize = 1552;

// Huawei's logd drops info/warn under load, so everything is logged as error.
#define LOG(...) __android_log_print(ANDROID_LOG_ERROR, "HvrShim", __VA_ARGS__)
#define EXPORT extern "C" __attribute__((visibility("default")))
#define CHECK_LOG(call)                                    \
    do {                                                   \
        static int n_;                                     \
        XrResult r_ = (call);                              \
        if (r_ != XR_SUCCESS && n_++ < 20) LOG("%s -> %d", #call, r_); \
    } while (0)

namespace {

void *g_hvr;                       // Huawei loader
XrInstance g_instance;
XrSession g_session;
jobject g_activity;

// Huawei's JNI helpers detach a thread they had to attach, which invalidates their own references, so
// every thread that calls the runtime is kept attached until it exits.
JavaVM *g_vm;
struct Attached {
    bool mine = false;
    Attached() {
        JNIEnv *env;
        if (g_vm && g_vm->GetEnv((void **)&env, JNI_VERSION_1_6) == JNI_EDETACHED)
            mine = g_vm->AttachCurrentThread(&env, nullptr) == JNI_OK;
    }
    ~Attached() { if (mine) g_vm->DetachCurrentThread(); }
};
void attachThread() { thread_local Attached a; }

#define REAL(fn) (attachThread(), [] { static auto f = (PFN_##fn)dlsym(g_hvr, #fn); return f; }())

// ---------------------------------------------------------------- EGL
std::recursive_mutex g_eglLock;
EGLDisplay g_dpy;
EGLContext g_appCtx, g_rtCtx;
EGLSurface g_rtSurf, g_rtPbuf;  // Huawei takes the window surface once the session begins
EGLConfig g_rtConfig;
ANativeWindow *g_window;

// Saves the app's EGL binding, optionally binds the runtime's own context, restores on exit.
// Huawei binds its context on whatever thread calls it, so every runtime call that may do that is
// wrapped.
bool g_sessionBegun;
struct RtScope {
    EGLDisplay dpy = eglGetCurrentDisplay();
    EGLSurface draw = eglGetCurrentSurface(EGL_DRAW), read = eglGetCurrentSurface(EGL_READ);
    EGLContext ctx = eglGetCurrentContext();
    bool locked;
    explicit RtScope(bool bind = true) : locked(bind) {
        if (locked) {
            g_eglLock.lock();
            current();
        }
    }
    void current() {
        if (!g_rtCtx || eglGetCurrentContext() == g_rtCtx) return;
        if (!g_sessionBegun && eglMakeCurrent(g_dpy, g_rtSurf, g_rtSurf, g_rtCtx)) return;
        static int n;
        if (!eglMakeCurrent(g_dpy, g_rtPbuf, g_rtPbuf, g_rtCtx) && n++ < 20)
            LOG("bind runtime context failed 0x%x", eglGetError());
    }
    ~RtScope() {
        // A switch makes the driver flush, so only undo one that happened.
        if (g_dpy && (eglGetCurrentContext() != ctx || eglGetCurrentSurface(EGL_DRAW) != draw ||
                      eglGetCurrentSurface(EGL_READ) != read))
            eglMakeCurrent(dpy ? dpy : g_dpy, draw, read, ctx);
        if (locked) g_eglLock.unlock();
    }
};

jclass loadAppClass(JNIEnv *env, const char *name) {  // FindClass does not see the app's classes from a native thread
    jobject loader = env->CallObjectMethod(
        g_activity, env->GetMethodID(env->GetObjectClass(g_activity), "getClassLoader", "()Ljava/lang/ClassLoader;"));
    auto cls = (jclass)env->CallObjectMethod(
        loader, env->GetMethodID(env->GetObjectClass(loader), "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;"),
        env->NewStringUTF(name));
    if (env->ExceptionCheck()) { env->ExceptionDescribe(); env->ExceptionClear(); return nullptr; }
    return cls;
}

ANativeWindow *findWindow() {
    attachThread();
    JNIEnv *env = nullptr;
    g_vm->GetEnv((void **)&env, JNI_VERSION_1_6);
    env->PushLocalFrame(16);
    ANativeWindow *w = nullptr;
    if (jclass cls = loadAppClass(env, "com.thru3d.hvr.HvrWindow")) {
        jobject surface = env->CallStaticObjectMethod(
            cls, env->GetStaticMethodID(cls, "find", "(Landroid/app/Activity;)Landroid/view/Surface;"), g_activity);
        if (env->ExceptionCheck()) { env->ExceptionDescribe(); env->ExceptionClear(); }
        else if (surface) w = ANativeWindow_fromSurface(env, surface);
    }
    env->PopLocalFrame(nullptr);
    return w;
}

// In XR mode Godot draws to a pbuffer, so the surface of its view is free for Huawei. Android replaces that surface
// after the app was in the background.
bool openWindow() {
    ANativeWindow *w = nullptr;
    for (int i = 0; i < 500 && !(w = findWindow()); i++) usleep(10000);
    if (!w) { LOG("no window surface"); return false; }
    if (w == g_window) { ANativeWindow_release(w); return true; }
    if (g_rtSurf) eglDestroySurface(g_dpy, g_rtSurf);
    if (g_window) ANativeWindow_release(g_window);
    g_window = w;
    g_rtSurf = eglCreateWindowSurface(g_dpy, g_rtConfig, w, nullptr);
    LOG("window %p %dx%d, surface %p, egl 0x%x", w, ANativeWindow_getWidth(w), ANativeWindow_getHeight(w), g_rtSurf,
        g_rtSurf ? EGL_SUCCESS : eglGetError());
    return g_rtSurf != EGL_NO_SURFACE;
}

bool createRuntimeContext(const XrGraphicsBindingOpenGLESAndroidKHR &app) {
    g_dpy = app.display;
    g_appCtx = app.context;
    EGLint n = 0;
    eglGetConfigs(g_dpy, nullptr, 0, &n);
    std::vector<EGLConfig> cfgs(n);
    eglGetConfigs(g_dpy, cfgs.data(), n, &n);
    for (EGLConfig c : cfgs) {
        auto attr = [&](EGLint a) { EGLint v = 0; eglGetConfigAttrib(g_dpy, c, a, &v); return v; };
        const EGLint both = EGL_WINDOW_BIT | EGL_PBUFFER_BIT;
        if (!(attr(EGL_RENDERABLE_TYPE) & EGL_OPENGL_ES3_BIT_KHR) || (attr(EGL_SURFACE_TYPE) & both) != both)
            continue;
        if (attr(EGL_RED_SIZE) != 8 || attr(EGL_GREEN_SIZE) != 8 || attr(EGL_BLUE_SIZE) != 8 ||
            attr(EGL_ALPHA_SIZE) != 8 || attr(EGL_DEPTH_SIZE) != 24 || attr(EGL_STENCIL_SIZE) != 0 ||
            attr(EGL_SAMPLES) != 0)
            continue;
        const EGLint ctxAttr[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
        g_rtCtx = eglCreateContext(g_dpy, c, g_appCtx, ctxAttr);
        if (!g_rtCtx) { LOG("eglCreateContext(shared) failed 0x%x", eglGetError()); return false; }
        const EGLint pbAttr[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
        g_rtPbuf = eglCreatePbufferSurface(g_dpy, c, pbAttr);
        g_rtConfig = c;
        return openWindow();
    }
    LOG("no Huawei-compatible EGL config");
    return false;
}

// ---------------------------------------------------------------- runtime loading
// Same steps as ALVR's hvr.rs: Huawei's LibUpdateClient makes libvrsdk.so from the SDK server app
// visible to this process.
void loadHuaweiRuntime() {
    attachThread();
    JNIEnv *env = nullptr;
    g_vm->GetEnv((void **)&env, JNI_VERSION_1_6);
    jobject activity = g_activity;
    jclass cls = loadAppClass(env, "com.huawei.hvr.LibUpdateClient");
    if (!cls) return;
    jobject updater = env->NewObject(cls, env->GetMethodID(cls, "<init>", "(Landroid/content/Context;)V"), activity);
    jboolean updated = env->ExceptionCheck() ? false
                       : env->CallBooleanMethod(updater, env->GetMethodID(cls, "runUpdate", "()Z"));
    if (env->ExceptionCheck()) { env->ExceptionDescribe(); env->ExceptionClear(); updated = false; }
    LOG("LibUpdateClient.runUpdate = %d", updated);
    if (updated) return;
    jmethodID getPath = env->GetStaticMethodID(cls, "getVrSdkLibPath", "(Landroid/content/Context;)Ljava/lang/String;");
    jstring dir = (jstring)env->CallStaticObjectMethod(cls, getPath, activity);
    if (env->ExceptionCheck() || !dir) { env->ExceptionDescribe(); env->ExceptionClear(); LOG("no VR SDK path"); return; }
    const char *d = env->GetStringUTFChars(dir, nullptr);
    std::string path = std::string(d) + "/libvrsdk.so";
    env->ReleaseStringUTFChars(dir, d);
    jclass sys = env->FindClass("java/lang/System");
    env->CallStaticVoidMethod(sys, env->GetStaticMethodID(sys, "load", "(Ljava/lang/String;)V"),
                              env->NewStringUTF(path.c_str()));
    if (env->ExceptionCheck()) { env->ExceptionDescribe(); env->ExceptionClear(); }
    LOG("System.load(%s)", path.c_str());
}

// ---------------------------------------------------------------- spaces
// Huawei anchors a reference space to the head pose at creation time and only gets STAGE right once
// the session runs, so app reference spaces are virtual and created on the first frame.
struct Space {
    XrReferenceSpaceType type;
    XrPosef pose;
    XrSpace real;
};
std::mutex g_spaceLock;
std::set<Space *> g_spaces;
XrSpace g_viewSpace, g_stageSpace;

// Without the 6DoF kit the glasses only sense rotation, and their one controller, the CF20, likewise. Then the
// stage's origin is the head, so the floor goes a standing person's eye height below it.
bool g_3dof;
constexpr float kEyeHeight = 1.6f;

XrSpace realSpace(XrSpace s) {
    std::lock_guard<std::mutex> l(g_spaceLock);
    auto it = g_spaces.find(reinterpret_cast<Space *>(s));
    return it == g_spaces.end() ? s : (*it)->real;
}

XrSpace makeReference(XrReferenceSpaceType type, XrPosef pose) {
    XrReferenceSpaceCreateInfo ci{XR_TYPE_REFERENCE_SPACE_CREATE_INFO};
    ci.referenceSpaceType = type;
    if (g_3dof && type == XR_REFERENCE_SPACE_TYPE_STAGE) pose.position.y -= kEyeHeight;
    ci.poseInReferenceSpace = pose;
    XrSpace s = XR_NULL_HANDLE;
    CHECK_LOG(REAL(xrCreateReferenceSpace)(g_session, &ci, &s));
    return s;
}

void createPendingSpaces() {
    std::lock_guard<std::mutex> l(g_spaceLock);
    for (Space *s : g_spaces)
        if (!s->real) s->real = makeReference(XR_REFERENCE_SPACE_TYPE_STAGE, s->pose);
    if (!g_stageSpace) g_stageSpace = makeReference(XR_REFERENCE_SPACE_TYPE_STAGE, {{0, 0, 0, 1}, {0, 0, 0}});
    if (!g_viewSpace) g_viewSpace = makeReference(XR_REFERENCE_SPACE_TYPE_VIEW, {{0, 0, 0, 1}, {0, 0, 0}});
}

XrVector3f rotate(const XrQuaternionf &q, const XrVector3f &v) {
    XrVector3f t{2 * (q.y * v.z - q.z * v.y), 2 * (q.z * v.x - q.x * v.z), 2 * (q.x * v.y - q.y * v.x)};
    return {v.x + q.w * t.x + q.y * t.z - q.z * t.y, v.y + q.w * t.y + q.z * t.x - q.x * t.z,
            v.z + q.w * t.z + q.x * t.y - q.y * t.x};
}

// ---------------------------------------------------------------- swapchains
// The app renders into textures owned here; Huawei's swapchain is only touched inside xrEndFrame,
// because its images are empty until acquired and calls outside a frame kill the process.
constexpr uint32_t kImages = 3;
struct Swapchain {
    XrSwapchainCreateInfo info;
    GLuint tex[kImages];
    GLsync fence[kImages];
    uint32_t next = 0, acquired = 0;
    int released = -1;
};

// Acquires the next Huawei image, lets draw() fill it with the runtime context bound, releases it.
template <typename F> void fillImage(RtScope &rt, XrSwapchain out, F draw) {
    XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = XR_INFINITE_DURATION;
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    uint32_t idx = 0, count = 0;
    CHECK_LOG(REAL(xrAcquireSwapchainImage)(out, &ai, &idx));
    CHECK_LOG(REAL(xrWaitSwapchainImage)(out, &wi));
    REAL(xrEnumerateSwapchainImages)(out, 0, &count, nullptr);
    std::vector<XrSwapchainImageOpenGLESKHR> imgs(count, {XR_TYPE_SWAPCHAIN_IMAGE_OPENGL_ES_KHR});
    REAL(xrEnumerateSwapchainImages)(out, count, &count, (XrSwapchainImageBaseHeader *)imgs.data());
    rt.current();  // the calls above may have rebound Huawei's context
    static int errs;
    if (idx < count && imgs[idx].image) {
        while (glGetError()) {}
        draw(imgs[idx].image);
        GLenum e = glGetError();
        if (e && errs++ < 10) LOG("fill gl error 0x%x", e);
        glFlush();
    } else if (errs++ < 10) LOG("Huawei image %u of %u has no texture", idx, count);
    CHECK_LOG(REAL(xrReleaseSwapchainImage)(out, &ri));
    rt.current();
}

XrSwapchain makeHuaweiSwapchain(uint32_t w, uint32_t h) {
    XrSwapchainCreateInfo c{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    c.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT;
    c.format = GL_RGBA8;
    c.width = w;
    c.height = h;
    c.sampleCount = c.arraySize = c.mipCount = c.faceCount = 1;
    XrSwapchain out = XR_NULL_HANDLE;
    XrResult r = REAL(xrCreateSwapchain)(g_session, &c, &out);
    LOG("Huawei swapchain %ux%u -> %d", w, h, r);
    return out;
}

// Huawei's xrWaitFrame blocks forever after a frame without layers, so empty frames show black.
constexpr uint32_t kBlankSize = 256;
XrSwapchain g_blank;
void blankLayer(RtScope &rt, XrCompositionLayerProjection &l, XrCompositionLayerProjectionView v[2]) {
    if (!g_blank) g_blank = makeHuaweiSwapchain(kBlankSize, kBlankSize);
    fillImage(rt, g_blank, [](GLuint image) {
        GLuint fbo;
        glGenFramebuffers(1, &fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, image, 0);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glDeleteFramebuffers(1, &fbo);
    });
    for (int e = 0; e < 2; e++) {
        v[e] = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
        v[e].pose.orientation.w = 1;
        v[e].fov = {-0.8f, 0.8f, 0.8f, -0.8f};
        v[e].subImage.swapchain = g_blank;
        v[e].subImage.imageRect.extent = {(int32_t)kBlankSize, (int32_t)kBlankSize};
    }
    l = {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    l.space = g_stageSpace;
    l.viewCount = 2;
    l.views = v;
}

XrQuaternionf mul(const XrQuaternionf &a, const XrQuaternionf &b) {
    return {a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y, a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
            a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w, a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z};
}
XrVector3f apply(const XrPosef &p, const XrVector3f &v) {
    XrVector3f r = rotate(p.orientation, v);
    return {r.x + p.position.x, r.y + p.position.y, r.z + p.position.z};
}
XrPosef inverse(const XrPosef &p) {
    XrQuaternionf q{-p.orientation.x, -p.orientation.y, -p.orientation.z, p.orientation.w};
    XrVector3f t = rotate(q, p.position);
    return {q, {-t.x, -t.y, -t.z}};
}
XrPosef compose(const XrPosef &a, const XrPosef &b) {
    return {mul(a.orientation, b.orientation), apply(a, b.position)};
}

GLuint compileShader(GLenum type, const char *src) {
    GLuint sh = glCreateShader(type);
    glShaderSource(sh, 1, &src, nullptr);
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512] = "";
        glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
        LOG("compositor shader: %s", log);
    }
    return sh;
}

int64_t nowNs() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

// ---------------------------------------------------------------- controllers
// Huawei's grip pose is its aim pose pitched up 30 degrees.
const XrQuaternionf kGripInAim{0.258819f, 0, 0, 0.965926f};
// The CF20 points straight ahead, and its ray starts at its front edge; a phone's starts at the top edge.
const XrPosef kCf20InAim{{0, 0, 0, 1}, {0, -0.014f, 0.048f}};
const XrPosef kPhoneInAim{{0, 0, 0, 1}, {0, 0, 0.08f}};
std::atomic<bool> g_phone;  // see updatePhoneInput

// The app's own pose spaces.
struct PoseSpace {
    int hand;
    XrSpace space;
};
std::vector<PoseSpace> g_poseSpaces;
// Huawei's controller code has no locks, so only one call at a time gets there.
std::mutex g_inputLock;

// Huawei also reports a controller coming or going on a thread of its own, and frees that controller's data right
// there. When xrSyncActions was using the data, it went on to overwrite memory and the app crashed, often seconds
// later and somewhere else. So a report waits here for the next xrSyncActions. Those that xrSyncActions makes
// itself go straight through; it repeats them until they have.
void (*g_controllerReport)(int hand, int status);
void *g_vrsdk;  // libvrsdk.so
std::vector<std::pair<int, int>> g_reports;
std::mutex g_reportLock;
thread_local bool t_syncing;

void holdReport(int hand, int status) {
    if (t_syncing) return g_controllerReport(hand, status);
    LOG("controller %d now has status %d", hand, status);
    std::lock_guard<std::mutex> l(g_reportLock);
    g_reports.push_back({hand, status});
}
void deliverReports() {
    std::vector<std::pair<int, int>> reports;
    {
        std::lock_guard<std::mutex> l(g_reportLock);
        reports.swap(g_reports);
    }
    for (auto [hand, status] : reports) g_controllerReport(hand, status);
}
// Replaces the function's address in libvrsdk's table, which Huawei registers it from in xrCreateInstance or later.
int hookReports(dl_phdr_info *info, size_t, void *) {
    if (!info->dlpi_name || !strstr(info->dlpi_name, "libvrsdk.so")) return 0;
    void *lib = g_vrsdk = dlopen(info->dlpi_name, RTLD_NOW | RTLD_NOLOAD);
    void *real = lib ? dlsym(lib, "_ZN10Controller24controllerStatusCallBackEi21HVR_CONTROLLER_STATUS") : nullptr;
    int hooked = 0;
    for (int i = 0; real && i < info->dlpi_phnum; i++) {
        if (info->dlpi_phdr[i].p_type != PT_GNU_RELRO) continue;
        auto **slot = (void **)(info->dlpi_addr + info->dlpi_phdr[i].p_vaddr);
        for (void **end = slot + info->dlpi_phdr[i].p_memsz / sizeof(*slot); slot < end; slot++) {
            const size_t page = sysconf(_SC_PAGESIZE);
            if (*slot != real || mprotect((void *)((uintptr_t)slot & ~(page - 1)), page, PROT_READ | PROT_WRITE)) continue;
            g_controllerReport = (void (*)(int, int))real;
            *slot = (void *)holdReport;
            hooked++;
        }
    }
    LOG("controller reports: %d of 2 addresses redirected", hooked);
    return 1;
}

std::map<XrAction, XrActionType> g_types;
// Huawei has no 2D input. A 2D action of the app is two float actions there: its handle is the one for x, and this
// gives the one for y.
std::map<XrAction, XrAction> g_stickY;
// The CF20's or phone's. Its trigger is read by two actions, one of them boolean.
XrAction g_padX, g_padClick;
std::set<XrAction> g_trigger;

// Places the CF20, which only knows its rotation, with the arm model of Monado CV10 (cv10_arm_model_apply), which
// takes it from Huawei's: the torso turns towards where the head faces while the controller moves, so looking around
// does not move the hand, and raising the controller stretches the arm and shifts the elbow.
XrQuaternionf conjugate(const XrQuaternionf &q) { return {-q.x, -q.y, -q.z, q.w}; }
float angleBetween(const XrQuaternionf &a, const XrQuaternionf &b) {
    return 2 * acosf(fminf(fabsf(a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w), 1));
}
// Normalized blend of two rotations, the short way round.
XrQuaternionf blendQuat(const XrQuaternionf &a, const XrQuaternionf &b, float t) {
    const float u = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w < 0 ? -t : t, v = 1 - t;
    XrQuaternionf q{a.x * v + b.x * u, a.y * v + b.y * u, a.z * v + b.z * u, a.w * v + b.w * u};
    const float n = sqrtf(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return {q.x / n, q.y / n, q.z / n, q.w / n};
}
// The wrist, from the controller's rotation and the head's pose in the stage.
XrVector3f armModel(const XrQuaternionf &orientation, const XrPosef &head, XrTime t) {  // with g_inputLock held
    static struct {
        XrQuaternionf torso, previous;
        XrTime time;
    } arm;
    // The model turns the torso a step per sample, so predictions a moment apart must not count as samples.
    if (!arm.time || t - arm.time >= 10000000) {
        const XrVector3f f = rotate(head.orientation, {0, 0, -1});
        XrQuaternionf facing = arm.time ? arm.torso : XrQuaternionf{0, 0, 0, 1};
        if (f.x * f.x + f.z * f.z > 0.000001f) {
            const float half = atan2f(-f.x, -f.z) / 2;
            facing = {0, sinf(half), 0, cosf(half)};
        }
        if (arm.time) {
            const float speed = angleBetween(orientation, arm.previous) / ((t - arm.time) * 1e-9f);
            arm.torso = blendQuat(arm.torso, facing, fminf(fmaxf((speed - 0.2f) / 45, 0), 0.1f));
        } else arm.torso = facing;
        arm.time = t;
        arm.previous = orientation;
    }
    const XrQuaternionf relative = mul(conjugate(arm.torso), orientation);
    const XrVector3f point = rotate(relative, {0, 0, -1});
    const float extension = fminf(fmaxf(asinf(fminf(fmaxf(point.y, -1), 1)) / (float)(M_PI / 3), 0), 1);
    // The shortest rotation from straight ahead to where it points, about an axis square to both.
    const float w = 1 - point.z, n = sqrtf(point.x * point.x + point.y * point.y + w * w);
    const XrQuaternionf swing = n > 0.001f ? XrQuaternionf{point.y / n, -point.x / n, 0, w / n} : XrQuaternionf{0, 1, 0, 0};
    const float turn = angleBetween(swing, {0, 0, 0, 1}) / (float)M_PI;
    const XrQuaternionf damped = blendQuat({0, 0, 0, 1}, swing, (1 - powf(turn, 6)) * (0.4f + 0.24f * extension));
    const XrQuaternionf forearm = mul(arm.torso, mul(conjugate(damped), relative));
    const XrVector3f elbow = rotate(arm.torso, {0.22f - 0.13f * extension, -0.75f + 0.20f * extension,
                                                0.26f - 0.10f * extension});
    const XrVector3f wrist = rotate(forearm, {0, 0, -0.65f}), &h = head.position;
    return {h.x + elbow.x + wrist.x, h.y + elbow.y + wrist.y, h.z + elbow.z + wrist.z};
}

bool place3Dof(int hand, XrSpace base, XrTime t, XrSpaceLocation *loc) {
    XrSpaceLocation head{XR_TYPE_SPACE_LOCATION}, in{XR_TYPE_SPACE_LOCATION};
    // Huawei gives one stage space's pose in another without any valid flags, and may flag only the head's rotation.
    if (hand != 1 || !(loc->locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) || !g_viewSpace || !g_stageSpace ||
        XR_FAILED(REAL(xrLocateSpace)(g_viewSpace, g_stageSpace, t, &head)) ||
        !(head.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT) ||
        XR_FAILED(REAL(xrLocateSpace)(base, g_stageSpace, t, &in))) {
        loc->locationFlags = 0;
        return false;
    }
    // Huawei pitches the aim pose 30 degrees down from every controller's body, but the CF20 is pointed like a remote.
    // The model works in the stage, so that it does not depend on the space asked for.
    const XrQuaternionf q = mul(in.pose.orientation, mul(loc->pose.orientation, kGripInAim));
    const XrPosef aim = compose({q, armModel(q, head.pose, t)}, inverse(g_phone ? kPhoneInAim : kCf20InAim));
    loc->pose = compose(inverse(in.pose), aim);
    loc->locationFlags = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT |
                         XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT;
    return true;
}

// Whether Huawei takes its 3DoF input from the phone, as chosen for its VR home, instead of from the CF20. It asks
// libvrsdk as Huawei's xrGetControllerTypeHW does, which the runtime does not hand out.
void updatePhoneInput() {  // with g_inputLock held
    static int n;
    if (n++ % 30 || !g_vrsdk) return;
    attachThread();
    static auto framework = (void *(*)())dlsym(g_vrsdk, "_ZN12HvrFramework11GetInstanceEv");
    static auto isPhone = (bool (*)(void *))dlsym(g_vrsdk, "_ZN12HvrFramework17IsPhoneControllerEv");
    const bool now = framework && isPhone && isPhone(framework());
    if (now != g_phone || n == 1) LOG("phone input: %d (query %d)", now, framework && isPhone);
    g_phone = now;
}

// The touchpad stands in for a stick that rests wherever the finger lands: a swipe to the left starts on the right
// half, so the finger's place itself would first push the stick right.
struct {
    bool touched, click;
    XrVector2f start, stick;
} g_pad;
void updatePad(XrSession s) {  // with g_inputLock held
    XrActionStateGetInfo g{XR_TYPE_ACTION_STATE_GET_INFO};
    REAL(xrStringToPath)(g_instance, "/user/hand/right", &g.subactionPath);
    XrActionStateFloat x{XR_TYPE_ACTION_STATE_FLOAT}, y{XR_TYPE_ACTION_STATE_FLOAT};
    XrActionStateBoolean click{XR_TYPE_ACTION_STATE_BOOLEAN};
    if (!g_padX) return;
    g.action = g_padX;
    REAL(xrGetActionStateFloat)(s, &g, &x);
    g.action = g_stickY[g_padX];
    REAL(xrGetActionStateFloat)(s, &g, &y);
    if (!x.isActive || !y.isActive) { g_pad = {}; return; }
    g.action = g_padClick;
    g_pad.click = g_padClick && XR_SUCCEEDED(REAL(xrGetActionStateBoolean)(s, &g, &click)) && click.isActive && click.currentState;
    const XrVector2f at{x.currentState, y.currentState};
    const bool touched = hypotf(at.x, at.y) < 1.3f;  // it reports the corner -1, -1 while it is not touched
    if (touched && !g_pad.touched) g_pad.start = at;
    g_pad.touched = touched;
    g_pad.stick = {0, 0};
    if (!touched) return;
    constexpr float dead = 0.12f, full = 0.6f;
    const float dx = at.x - g_pad.start.x, dy = at.y - g_pad.start.y, moved = hypotf(dx, dy);
    if (moved > full) g_pad.start = {at.x - dx * full / moved, at.y - dy * full / moved};  // follows, so turning back acts at once
    if (moved > dead) {
        const float k = std::min(1.f, (moved - dead) / (full - dead)) / moved;
        g_pad.stick = {dx * k, -dy * k};  // its y grows towards the user
    }
}

// ---------------------------------------------------------------- compositor
// Huawei accepts one layer per frame; Godot sends its projection layer and a quad for each menu or web page. They are
// merged here into one image per eye.
struct Compositor {
    // One for plain textures, and one for texture arrays, as Godot draws both eyes into one.
    struct Program {
        GLuint id;
        GLint pos, rect, mode, raw, layer;
    } programs[2] = {};
    GLuint samplers[2] = {}, vao = 0;  // the second sampler is for textures with smaller copies of themselves
    bool canReadRaw = false;
    std::map<GLuint, GLuint> targets;  // framebuffer of each Huawei image
    XrSwapchain eye[2] = {};

    void init() {
        if (eye[0]) return;
        GLuint vs = compileShader(GL_VERTEX_SHADER, "#version 300 es\n"
            "uniform vec4 pos[4]; uniform vec4 rect; out vec2 uv;\n"
            "void main() { gl_Position = pos[gl_VertexID];\n"
            "  uv = rect.xy + rect.zw * vec2(gl_VertexID & 1, gl_VertexID >> 1); }");
        // The target holds sRGB-encoded bytes. raw: the texture's own are read undecoded, so they are copied
        // as they are, and only see-through premultiplied pixels need the slow conversion. Others are encoded
        // after sampling. mode: 0 opaque, 1 premultiplied alpha, 2 straight alpha.
        const std::string body =
            "uniform int mode; uniform bool raw; in vec2 uv; out vec4 c;\n"
            "void main() { vec4 t = READ; float a = mode == 0 ? 1.0 : t.a;\n"
            "  if (raw && (mode != 1 || a >= 1.0)) { c = vec4(t.rgb * a, a); return; }\n"
            "  if (a <= 0.0) { c = vec4(0.0); return; }\n"
            "  vec3 l = raw ? mix(t.rgb / 12.92, pow((t.rgb + 0.055) / 1.055, vec3(2.4)), step(0.04045, t.rgb)) : t.rgb;\n"
            "  if (mode == 1) l /= a;\n"
            "  l = clamp(l, 0.0, 1.0);\n"
            "  vec3 e = mix(l * 12.92, 1.055 * pow(l, vec3(1.0 / 2.4)) - 0.055, step(0.0031308, l));\n"
            "  c = vec4(e * a, a); }";
        const std::string head = "#version 300 es\nprecision highp float;\n";
        const std::string reads[] = {
            "uniform highp sampler2D tex;\n#define READ texture(tex, uv)\n",
            "uniform highp sampler2DArray tex; uniform float layer;\n#define READ texture(tex, vec3(uv, layer))\n"};
        for (int k = 0; k < 2; k++) {
            Program &p = programs[k];
            p.id = glCreateProgram();
            glAttachShader(p.id, vs);
            glAttachShader(p.id, compileShader(GL_FRAGMENT_SHADER, (head + reads[k] + body).c_str()));
            glLinkProgram(p.id);
            p.pos = glGetUniformLocation(p.id, "pos");
            p.rect = glGetUniformLocation(p.id, "rect");
            p.mode = glGetUniformLocation(p.id, "mode");
            p.raw = glGetUniformLocation(p.id, "raw");
            p.layer = glGetUniformLocation(p.id, "layer");
        }
        glGenVertexArrays(1, &vao);
        const char *ext = (const char *)glGetString(GL_EXTENSIONS);
        canReadRaw = ext && strstr(ext, "GL_EXT_texture_sRGB_decode");
        glGenSamplers(2, samplers);
        for (int k = 0; k < 2; k++) {
            glSamplerParameteri(samplers[k], GL_TEXTURE_MIN_FILTER, k ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
            glSamplerParameteri(samplers[k], GL_TEXTURE_MAG_FILTER, GL_LINEAR);
            glSamplerParameteri(samplers[k], GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glSamplerParameteri(samplers[k], GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            if (canReadRaw) glSamplerParameteri(samplers[k], GL_TEXTURE_SRGB_DECODE_EXT, GL_SKIP_DECODE_EXT);
        }
        LOG("reading sRGB undecoded: %d", canReadRaw);
        for (XrSwapchain &e : eye) e = makeHuaweiSwapchain(kEyeSize, kEyeSize);
    }

    void draw(const XrSwapchainSubImage &sub, XrCompositionLayerFlags flags, const XrVector4f pos[4]) {
        auto *sc = (Swapchain *)sub.swapchain;
        if (!sc || sc->released < 0) return;
        if (sc->fence[sc->released]) glWaitSync(sc->fence[sc->released], 0, GL_TIMEOUT_IGNORED);
        const bool array = sc->info.arraySize > 1;
        const Program &p = programs[array];
        glUseProgram(p.id);
        glBindTexture(array ? GL_TEXTURE_2D_ARRAY : GL_TEXTURE_2D, sc->tex[sc->released]);
        glBindSampler(0, samplers[sc->info.mipCount > 1]);
        glUniform4fv(p.pos, 4, &pos[0].x);
        float tw = sc->info.width, th = sc->info.height;
        const XrRect2Di &r = sub.imageRect;
        glUniform4f(p.rect, r.offset.x / tw, r.offset.y / th, r.extent.width / tw, r.extent.height / th);
        glUniform1i(p.mode, !(flags & XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT) ? 0
                            : flags & XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT ? 2 : 1);
        glUniform1i(p.raw, canReadRaw && sc->info.format == GL_SRGB8_ALPHA8);
        if (array) glUniform1f(p.layer, sub.imageArrayIndex);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }

    // views: current eye poses in base space, which every layer is drawn for.
    void run(RtScope &rt, const XrFrameEndInfo *fi, XrSpace base, XrCompositionLayerProjectionView views[2]) {
        for (int e = 0; e < 2; e++) {
            fillImage(rt, eye[e], [&](GLuint image) {
                GLuint &fbo = targets[image];
                if (fbo) glBindFramebuffer(GL_FRAMEBUFFER, fbo);
                else {
                    glGenFramebuffers(1, &fbo);
                    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
                    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, image, 0);
                    LOG("eye %d draws to a new image %u, status 0x%x", e, image, glCheckFramebufferStatus(GL_FRAMEBUFFER));
                }
                glDisable(GL_SCISSOR_TEST);
                glDisable(GL_DEPTH_TEST);
                glDisable(GL_CULL_FACE);
                glEnable(GL_BLEND);
                glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
                glViewport(0, 0, kEyeSize, kEyeSize);
                glClearColor(0, 0, 0, 1);
                glClear(GL_COLOR_BUFFER_BIT);
                glBindVertexArray(vao);
                glActiveTexture(GL_TEXTURE0);
                const XrFovf &f = views[e].fov;
                const float l = tanf(f.angleLeft), r = tanf(f.angleRight), u = tanf(f.angleUp), d = tanf(f.angleDown);
                auto clip = [&](const XrVector3f &p) {
                    return XrVector4f{(2 * p.x + (r + l) * p.z) / (r - l), (2 * p.y + (u + d) * p.z) / (u - d), 0, -p.z};
                };
                for (uint32_t i = 0; i < fi->layerCount; i++) {
                    if (!fi->layers[i]) continue;
                    XrVector4f pos[4];
                    if (fi->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) {
                        // Huawei shows the image as is, so turn it from the head pose it was rendered at to the current one.
                        auto *pl = (const XrCompositionLayerProjection *)fi->layers[i];
                        const XrCompositionLayerProjectionView &v = pl->views[e];
                        XrQuaternionf q = mul(inverse(views[e].pose).orientation, v.pose.orientation);
                        for (int k = 0; k < 4; k++)
                            pos[k] = clip(rotate(q, {tanf(k & 1 ? v.fov.angleRight : v.fov.angleLeft),
                                                     tanf(k >> 1 ? v.fov.angleUp : v.fov.angleDown), -1}));
                        draw(v.subImage, pl->layerFlags, pos);
                    } else if (fi->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_QUAD) {
                        auto *q = (const XrCompositionLayerQuad *)fi->layers[i];
                        if (q->eyeVisibility == (e ? XR_EYE_VISIBILITY_LEFT : XR_EYE_VISIBILITY_RIGHT)) continue;
                        XrSpaceLocation loc{XR_TYPE_SPACE_LOCATION};
                        loc.pose.orientation.w = 1;
                        XrSpace qs = realSpace(q->space);
                        if (qs && qs != base) REAL(xrLocateSpace)(qs, base, fi->displayTime, &loc);
                        XrPosef m = compose(inverse(views[e].pose), compose(loc.pose, q->pose));
                        for (int k = 0; k < 4; k++)
                            pos[k] = clip(apply(m, {q->size.width * ((k & 1) - 0.5f), q->size.height * ((k >> 1) - 0.5f), 0}));
                        draw(q->subImage, q->layerFlags, pos);
                    }
                }
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
            });
            views[e].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW;
            views[e].next = nullptr;
            views[e].subImage = {eye[e], {{0, 0}, {kEyeSize, kEyeSize}}, 0};
        }
    }
} g_comp;

std::atomic<int64_t> g_displayTime{0};  // of the frame being drawn
bool g_frameBegun;
bool g_announceProfile;  // see xrPollEvent

const char *kHuawei = "/interaction_profiles/huawei/6dof_controller";
const char *kHuawei3Dof = "/interaction_profiles/huawei/controller";  // the CF20
const char *kTouch = "/interaction_profiles/oculus/touch_controller";

std::string pathString(XrPath p) {
    char buf[XR_MAX_PATH_LENGTH] = "";
    uint32_t n = 0;
    if (p) REAL(xrPathToString)(g_instance, p, sizeof(buf), &n, buf);
    return buf;
}

bool endsWith(const std::string &s, const char *end) {
    const size_t n = strlen(end);
    return s.size() >= n && !s.compare(s.size() - n, n, end);
}

// Huawei's SDK writes over ten thousand lines a second from inside this process (an error for every button of a
// controller that is off, a line per input sync), which keeps the phone's log service busy on a whole core.
// Android 10 lacks these functions, so they are looked up.
void (*g_logd)(const __android_log_message *);
void quietHuawei(const __android_log_message *m) {
    for (const char *tag : {"CtrlCpp", "HxrController", "HxrSession", "HvrFramework", "HvrFrameworkClass", "VrParamsRequester",
                            "DefaultController", "VrControllerManager", "HvrControllerClass", "RenderModule", "VRRenderImplCommon"})
        if (m->tag && !strcmp(m->tag, tag)) return;
    g_logd(m);
}

}  // namespace

// ================================================================ exported OpenXR API
#define PASS(fn, params, args) \
    EXPORT XrResult XRAPI_CALL fn params { return REAL(fn) args; }

PASS(xrGetInstanceProperties, (XrInstance i, XrInstanceProperties *p), (i, p))
PASS(xrResultToString, (XrInstance i, XrResult v, char b[XR_MAX_RESULT_STRING_SIZE]), (i, v, b))
PASS(xrGetSystem, (XrInstance i, const XrSystemGetInfo *g, XrSystemId *s), (i, g, s))
PASS(xrStringToPath, (XrInstance i, const char *s, XrPath *p), (i, s, p))
PASS(xrPathToString, (XrInstance i, XrPath p, uint32_t c, uint32_t *n, char *b), (i, p, c, n, b))
PASS(xrCreateActionSet, (XrInstance i, const XrActionSetCreateInfo *c, XrActionSet *a), (i, c, a))
PASS(xrDestroyActionSet, (XrActionSet a), (a))
PASS(xrRequestExitSession, (XrSession s), (s))
PASS(xrDestroyInstance, (XrInstance i), (i))

EXPORT XrResult XRAPI_CALL xrGetSystemProperties(XrInstance i, XrSystemId id, XrSystemProperties *p) {
    void *next = p->next;  // newer than this runtime
    p->next = nullptr;
    XrResult r = REAL(xrGetSystemProperties)(i, id, p);
    p->next = next;
    static bool logged;
    if (!logged) LOG("system \"%s\" layers %u size %ux%u position %d -> %d", p->systemName, p->graphicsProperties.maxLayerCount,
                     p->graphicsProperties.maxSwapchainImageWidth, p->graphicsProperties.maxSwapchainImageHeight,
                     p->trackingProperties.positionTracking, r);
    logged = true;
    // The app's swapchains and layers are this file's own.
    p->graphicsProperties = {8192, 8192, XR_MIN_COMPOSITION_LAYERS_SUPPORTED};
    return r;
}

EXPORT XrResult XRAPI_CALL xrEnumerateViewConfigurations(XrInstance, XrSystemId, uint32_t cap, uint32_t *n,
                                                         XrViewConfigurationType *t) {
    *n = 1;
    if (cap) t[0] = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
    return XR_SUCCESS;
}

EXPORT XrResult XRAPI_CALL xrEnumerateViewConfigurationViews(XrInstance i, XrSystemId s, XrViewConfigurationType t,
                                                             uint32_t cap, uint32_t *n, XrViewConfigurationView *v) {
    *n = 2;
    if (!cap) return XR_SUCCESS;
    if (cap < 2) return XR_ERROR_SIZE_INSUFFICIENT;
    XrViewConfigurationView own[2] = {{XR_TYPE_VIEW_CONFIGURATION_VIEW}, {XR_TYPE_VIEW_CONFIGURATION_VIEW}};
    XrResult r = REAL(xrEnumerateViewConfigurationViews)(i, s, t, 2, n, own);
    static bool logged;
    if (!logged) LOG("Huawei recommends %ux%u per eye -> %d", own[0].recommendedImageRectWidth, own[0].recommendedImageRectHeight, r);
    logged = true;
    for (int e = 0; e < 2; e++) {
        v[e].recommendedImageRectWidth = v[e].recommendedImageRectHeight = kAppEyeSize;
        v[e].maxImageRectWidth = v[e].maxImageRectHeight = 4096;
        v[e].recommendedSwapchainSampleCount = v[e].maxSwapchainSampleCount = 1;
    }
    return r;
}

EXPORT XrResult XRAPI_CALL xrEnumerateApiLayerProperties(uint32_t, uint32_t *n, XrApiLayerProperties *) {
    *n = 0;
    return XR_SUCCESS;
}

EXPORT XrResult XRAPI_CALL xrEnumerateReferenceSpaces(XrSession, uint32_t cap, uint32_t *n, XrReferenceSpaceType *t) {
    static const XrReferenceSpaceType types[] = {XR_REFERENCE_SPACE_TYPE_VIEW, XR_REFERENCE_SPACE_TYPE_LOCAL,
                                                 XR_REFERENCE_SPACE_TYPE_STAGE};
    *n = 3;
    if (!cap) return XR_SUCCESS;
    if (cap < 3) return XR_ERROR_SIZE_INSUFFICIENT;
    memcpy(t, types, sizeof(types));
    return XR_SUCCESS;
}

EXPORT XrResult XRAPI_CALL xrCreateAction(XrActionSet set, const XrActionCreateInfo *c, XrAction *a) {
    XrActionCreateInfo info = *c;
    info.next = nullptr;
    std::vector<XrPath> hands;  // Godot also names trackers and the like
    for (uint32_t k = 0; k < c->countSubactionPaths; k++) {
        const std::string p = pathString(c->subactionPaths[k]);
        if (p == "/user/hand/left" || p == "/user/hand/right") hands.push_back(c->subactionPaths[k]);
    }
    info.countSubactionPaths = hands.size();
    info.subactionPaths = hands.data();
    XrAction y = XR_NULL_HANDLE;
    if (c->actionType == XR_ACTION_TYPE_VECTOR2F_INPUT) {
        info.actionType = XR_ACTION_TYPE_FLOAT_INPUT;
        snprintf(info.actionName, sizeof(info.actionName), "%.61s_y", c->actionName);
        snprintf(info.localizedActionName, sizeof(info.localizedActionName), "%.125s Y", c->localizedActionName);
        XrResult r = REAL(xrCreateAction)(set, &info, &y);
        if (XR_FAILED(r)) { LOG("action %s -> %d", info.actionName, r); return r; }
        snprintf(info.actionName, sizeof(info.actionName), "%.61s_x", c->actionName);
        snprintf(info.localizedActionName, sizeof(info.localizedActionName), "%.125s X", c->localizedActionName);
    }
    XrResult r = REAL(xrCreateAction)(set, &info, a);
    if (XR_FAILED(r)) { LOG("action %s -> %d", info.actionName, r); return r; }
    g_types[*a] = c->actionType;
    if (y) g_stickY[*a] = y;
    return r;
}

EXPORT XrResult XRAPI_CALL xrDestroyAction(XrAction a) {
    auto y = g_stickY.find(a);
    if (y != g_stickY.end()) {
        REAL(xrDestroyAction)(y->second);
        g_stickY.erase(y);
    }
    g_types.erase(a);
    return REAL(xrDestroyAction)(a);
}

EXPORT XrResult XRAPI_CALL xrAttachSessionActionSets(XrSession s, const XrSessionActionSetsAttachInfo *i) {
    XrResult r = REAL(xrAttachSessionActionSets)(s, i);
    LOG("xrAttachSessionActionSets -> %d", r);
    g_announceProfile = XR_SUCCEEDED(r);
    return r;
}

// Vibration commands share the controllers' radio with their motion data. A game that sends one every frame, about
// 100 a second, crowds that out and both controllers are lost for seconds. So each hand gets a few at once and then
// 10 a second; what is asked for in between is merged into the next one.
constexpr int64_t kVibrationGap = 100000000;
struct Vibration {
    XrHapticActionInfo info;
    XrHapticVibration next;  // the merged command
    int merged;              // how many requests are in it, 0 for none
    int64_t asked, slot, end;
};
static std::map<XrPath, Vibration> g_vibration;  // by hand, under g_inputLock

static void sendVibration(XrSession s, Vibration &v) {
    const int64_t now = nowNs();
    if (!v.merged || v.slot > now + 3 * kVibrationGap) return;
    // Still being asked for every frame: bridge the time to the next command.
    if (v.merged > 1 && now - v.asked < 40000000) v.next.duration = std::max<XrDuration>(v.next.duration, kVibrationGap * 5 / 4);
    REAL(xrApplyHapticFeedback)(s, &v.info, (const XrHapticBaseHeader *)&v.next);
    v.slot = std::max(v.slot, now) + kVibrationGap;
    v.end = now + v.next.duration;
    v.merged = 0;
}

EXPORT XrResult XRAPI_CALL xrStopHapticFeedback(XrSession s, const XrHapticActionInfo *i) {
    std::lock_guard<std::mutex> l(g_inputLock);
    Vibration &v = g_vibration[i->subactionPath];
    if (v.end - nowNs() < 2 * kVibrationGap) return XR_SUCCESS;  // ends by itself about as soon
    v.end = 0;
    return REAL(xrStopHapticFeedback)(s, i);
}

EXPORT XrResult XRAPI_CALL xrApplyHapticFeedback(XrSession s, const XrHapticActionInfo *i, const XrHapticBaseHeader *h) {
    XrHapticVibration want = *(const XrHapticVibration *)h;  // the only kind without extensions
    if (want.amplitude <= 0) return xrStopHapticFeedback(s, i);
    if (want.duration == XR_MIN_HAPTIC_DURATION) want.duration = 20000000;
    std::lock_guard<std::mutex> l(g_inputLock);
    Vibration &v = g_vibration[i->subactionPath];
    if (v.merged) {
        want.amplitude = std::max(want.amplitude, v.next.amplitude);
        want.duration = std::max(want.duration, v.next.duration);
    }
    v.info = *i;
    v.next = want;
    v.merged++;
    v.asked = nowNs();
    sendVibration(s, v);
    return XR_SUCCESS;
}

EXPORT XrResult XRAPI_CALL xrSyncActions(XrSession s, const XrActionsSyncInfo *i) {
    std::lock_guard<std::mutex> l(g_inputLock);
    deliverReports();
    for (auto &v : g_vibration) sendVibration(s, v.second);
    t_syncing = true;
    CHECK_LOG(REAL(xrSyncActions)(s, i));
    t_syncing = false;
    if (g_3dof) {
        updatePhoneInput();
        updatePad(s);
    }
    return XR_SUCCESS;
}

// Godot asks for every action it has and logs each failure, so one that Huawei does not know is just inactive.
template <typename T, typename F> static void readState(F read, XrSession s, const XrActionStateGetInfo *g, T *o) {
    const XrResult r = read(s, g, o);
    if (XR_SUCCEEDED(r)) return;
    static std::set<XrAction> logged;
    if (logged.insert(g->action).second) LOG("action %p of type %d cannot be read: %d", g->action, g_types[g->action], r);
    o->isActive = o->changedSinceLastSync = XR_FALSE;
    o->currentState = {};
}

// In phone control a tap arrives as a click of the touchpad. It pulls the trigger, which a phone does not have.
EXPORT XrResult XRAPI_CALL xrGetActionStateBoolean(XrSession s, const XrActionStateGetInfo *g, XrActionStateBoolean *o) {
    std::lock_guard<std::mutex> l(g_inputLock);
    readState(REAL(xrGetActionStateBoolean), s, g, o);
    if (g_phone && g->action == g_padClick) o->currentState = XR_FALSE;
    if (g_phone && g_trigger.count(g->action)) o->isActive = XR_TRUE, o->currentState = g_pad.click;
    return XR_SUCCESS;
}

EXPORT XrResult XRAPI_CALL xrGetActionStateFloat(XrSession s, const XrActionStateGetInfo *g, XrActionStateFloat *o) {
    std::lock_guard<std::mutex> l(g_inputLock);
    readState(REAL(xrGetActionStateFloat), s, g, o);
    if (g_phone && g_trigger.count(g->action)) o->isActive = XR_TRUE, o->currentState = g_pad.click;
    return XR_SUCCESS;
}

// The 6DoF controllers' sticks do not return to zero, and their up/down axis is inverted.
constexpr float kStickDeadZone = 0.16f;
EXPORT XrResult XRAPI_CALL xrGetActionStateVector2f(XrSession s, const XrActionStateGetInfo *g, XrActionStateVector2f *o) {
    std::lock_guard<std::mutex> l(g_inputLock);
    XrActionStateFloat x{XR_TYPE_ACTION_STATE_FLOAT}, y{XR_TYPE_ACTION_STATE_FLOAT};
    readState(REAL(xrGetActionStateFloat), s, g, &x);
    XrActionStateGetInfo other = *g;
    other.action = g_stickY[g->action];
    readState(REAL(xrGetActionStateFloat), s, &other, &y);
    o->isActive = x.isActive && y.isActive;
    o->changedSinceLastSync = x.changedSinceLastSync || y.changedSinceLastSync;
    o->lastChangeTime = std::max(x.lastChangeTime, y.lastChangeTime);
    o->currentState = {0, 0};
    if (!o->isActive) return XR_SUCCESS;
    if (g_3dof) {
        if (g->action == g_padX) o->currentState = g_pad.stick;
        return XR_SUCCESS;
    }
    const float reach = hypotf(x.currentState, y.currentState);
    if (reach <= kStickDeadZone) return XR_SUCCESS;
    const float k = std::min(1.f, (reach - kStickDeadZone) / (1 - kStickDeadZone)) / reach;
    o->currentState = {x.currentState * k, -y.currentState * k};
    return XR_SUCCESS;
}

EXPORT XrResult XRAPI_CALL xrSuggestInteractionProfileBindings(XrInstance i,
                                                               const XrInteractionProfileSuggestedBinding *s) {
    std::string profile = pathString(s->interactionProfile);
    LOG("app suggests %u bindings for %s", s->countSuggestedBindings, profile.c_str());
    if (profile != kTouch) return XR_SUCCESS;
    XrSystemGetInfo gi{XR_TYPE_SYSTEM_GET_INFO, nullptr, XR_FORM_FACTOR_HEAD_MOUNTED_DISPLAY};
    XrSystemId id = 0;
    XrSystemProperties sys{XR_TYPE_SYSTEM_PROPERTIES};
    g_3dof = XR_SUCCEEDED(REAL(xrGetSystem)(i, &gi, &id)) && XR_SUCCEEDED(REAL(xrGetSystemProperties)(i, id, &sys)) &&
             !sys.trackingProperties.positionTracking;
    LOG("6DoF kit attached: %d", !g_3dof);
    // Huawei's runtime crashes when a second profile is suggested, so this decides for the 6DoF or the 3DoF controller.
    XrInteractionProfileSuggestedBinding out{XR_TYPE_INTERACTION_PROFILE_SUGGESTED_BINDING};
    REAL(xrStringToPath)(i, g_3dof ? kHuawei3Dof : kHuawei, &out.interactionProfile);
    // Huawei only reads the CF20 as the right hand's. See updatePad for its touchpad.
    static const std::map<std::string, const char *> cf20 = {
        {"thumbstick/x", "trackpad/x"}, {"thumbstick/y", "trackpad/y"}, {"a/click", "trackpad/click"},
        {"b/click", "back/click"}, {"trigger/value", "trigger/value"}, {"aim/pose", "aim/pose"},
        {"grip/pose", "aim/pose"}};
    static const std::string right = "/user/hand/right/input/";
    std::vector<XrActionSuggestedBinding> ok;
    auto add = [&](XrAction action, std::string p) {
        if (g_3dof) {
            auto to = p.compare(0, right.size(), right) ? cf20.end() : cf20.find(p.substr(right.size()));
            if (to == cf20.end()) return;
            if (to->first == "thumbstick/x") g_padX = action;
            if (to->first == "a/click") g_padClick = action;
            if (to->first == "trigger/value") g_trigger.insert(action);
            p = right + to->second;
        }
        size_t at = p.find("/squeeze/");
        if (at != std::string::npos) p.replace(at, 9, "/grip/");
        if (p == "/user/hand/right/input/system/click") p = "/user/hand/right/input/home/click";
        // Godot reads "trigger/value" with a boolean action too, for which Huawei has clicks.
        if (g_types[action] == XR_ACTION_TYPE_BOOLEAN_INPUT && endsWith(p, "/value")) p.replace(p.size() - 5, 5, "click");
        XrActionSuggestedBinding b{action, XR_NULL_PATH};
        REAL(xrStringToPath)(i, p.c_str(), &b.binding);
        out.countSuggestedBindings = 1;  // probe one at a time: one bad path rejects the whole set
        out.suggestedBindings = &b;
        XrResult r = REAL(xrSuggestInteractionProfileBindings)(i, &out);
        if (XR_SUCCEEDED(r)) ok.push_back(b);
        else LOG("binding rejected: %s -> %d", p.c_str(), r);
    };
    for (uint32_t k = 0; k < s->countSuggestedBindings; k++) {
        const XrAction action = s->suggestedBindings[k].action;
        const std::string p = pathString(s->suggestedBindings[k].binding);
        auto y = g_stickY.find(action);
        if (y == g_stickY.end()) add(action, p);
        else {
            add(action, p + "/x");
            add(y->second, p + "/y");
        }
    }
    out.countSuggestedBindings = ok.size();
    out.suggestedBindings = ok.data();
    CHECK_LOG(REAL(xrSuggestInteractionProfileBindings)(i, &out));
    LOG("%zu bindings accepted", ok.size());
    return XR_SUCCESS;
}

EXPORT XrResult XRAPI_CALL xrCreateActionSpace(XrSession s, const XrActionSpaceCreateInfo *c, XrSpace *o) {
    std::string sub = pathString(c->subactionPath);
    int hand = sub == "/user/hand/left" ? 0 : sub == "/user/hand/right" ? 1 : -1;
    std::lock_guard<std::mutex> l(g_inputLock);
    XrResult r = REAL(xrCreateActionSpace)(s, c, o);
    if (XR_SUCCEEDED(r) && hand >= 0) g_poseSpaces.push_back({hand, *o});
    return r;
}

// Always the Touch controllers, whose bindings are in use. One that sleeps just has no pose.
EXPORT XrResult XRAPI_CALL xrGetCurrentInteractionProfile(XrSession, XrPath hand, XrInteractionProfileState *o) {
    const std::string h = pathString(hand);
    o->interactionProfile = XR_NULL_PATH;
    if (h == "/user/hand/right" || (h == "/user/hand/left" && !g_3dof))
        REAL(xrStringToPath)(g_instance, kTouch, &o->interactionProfile);
    return XR_SUCCESS;
}

EXPORT XrResult XRAPI_CALL xrEnumerateInstanceExtensionProperties(const char *, uint32_t cap, uint32_t *n,
                                                                  XrExtensionProperties *p) {
    static const char *names[] = {XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME,
                                  XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME,
                                  XR_KHR_CONVERT_TIMESPEC_TIME_EXTENSION_NAME,
                                  XR_FB_DISPLAY_REFRESH_RATE_EXTENSION_NAME};
    constexpr uint32_t count = 4;
    *n = count;
    if (!cap) return XR_SUCCESS;
    if (cap < count) return XR_ERROR_SIZE_INSUFFICIENT;
    for (uint32_t i = 0; i < count; i++) {
        strcpy(p[i].extensionName, names[i]);
        p[i].extensionVersion = 1;
    }
    return XR_SUCCESS;
}

// Hardware video decoding. Thru3D asks mpv for "mediacodec", which passes the decoder's own buffers on as pictures;
// Huawei's decoder has too few for that and stops returning frames. "mediacodec-copy" runs the same decoder but copies
// each picture out and returns the buffer at once. The player must then draw its own RGBA copy of every picture, as it
// does on QIYU's VR700: it can keep the decoder's image only with "mediacodec".
using SetString = int (*)(void *, const char *, const char *);
SetString g_setOption, g_setProperty;

const char *decoderFor(const char *name, const char *value) {
    return !strcmp(name, "hwdec") && !strcmp(value, "mediacodec") ? "mediacodec-copy" : value;
}
int setOption(void *mpv, const char *name, const char *value) { return g_setOption(mpv, name, decoderFor(name, value)); }
int setProperty(void *mpv, const char *name, const char *value) { return g_setProperty(mpv, name, decoderFor(name, value)); }

void (*g_setDirect)(JNIEnv *, jobject, jlong, jboolean);

void JNICALL copyDecoderImages(JNIEnv *env, jobject self, jlong handle, jboolean) {
    g_setDirect(env, self, handle, JNI_FALSE);
}

void hookDecoder(JNIEnv *env, jobject activity) {
    // The app loads its player only when first needed; load it now so the changes are in place before any video.
    void *player = dlopen("libquest_mpv.so", RTLD_NOW);
    if (!player) { LOG("dlopen: %s", dlerror()); return; }
    g_setDirect = (decltype(g_setDirect))dlsym(player, "Java_org_vrpassthroughplayer_plugin_MpvSourceNative_setDirect");
    jobject loader = env->CallObjectMethod(env->GetObjectClass(activity),
        env->GetMethodID(env->FindClass("java/lang/Class"), "getClassLoader", "()Ljava/lang/ClassLoader;"));
    auto cls = (jclass)env->CallObjectMethod(loader,
        env->GetMethodID(env->FindClass("java/lang/ClassLoader"), "loadClass", "(Ljava/lang/String;)Ljava/lang/Class;"),
        env->NewStringUTF("org.vrpassthroughplayer.plugin.MpvSourceNative"));
    const JNINativeMethod method{"setDirect", "(JZ)V", (void *)copyDecoderImages};
    if (env->ExceptionCheck() || !g_setDirect || env->RegisterNatives(cls, &method, 1)) {
        env->ExceptionClear();
        LOG("hardware decoding: the player's setDirect was not found");
        return;  // leave "mediacodec": a player keeping decoder images would show nothing with copies
    }
    void *mpv = dlopen("libmpv.so", RTLD_NOW);
    g_setOption = mpv ? (SetString)dlsym(mpv, "mpv_set_option_string") : nullptr;
    g_setProperty = mpv ? (SetString)dlsym(mpv, "mpv_set_property_string") : nullptr;
    if (!g_setOption || !g_setProperty ||
        !hookImports("libquest_mpv.so", "mpv_set_option_string", (void *)setOption) ||
        !hookImports("libquest_mpv.so", "mpv_set_property_string", (void *)setProperty))
        LOG("hardware decoding: the player's mpv calls were not found");
}

// The app reads the depth model's input out of a mapped buffer byte by byte, on the thread that draws. This Mali does not
// cache such memory, which made that take 6 ms for every video frame, so the app gets a normal copy to read from.
void *mapForReading(GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access) {
    void *mapped = glMapBufferRange(target, offset, length, access);
    if (!mapped || target != GL_PIXEL_PACK_BUFFER || access != GL_MAP_READ_BIT) return mapped;
    thread_local std::vector<char> copy;  // the app maps one buffer at a time
    copy.resize(length);
    memcpy(copy.data(), mapped, length);
    return copy.data();
}

EXPORT XrResult XRAPI_CALL xrCreateInstance(const XrInstanceCreateInfo *ci, XrInstance *out) {
    // Godot asks for 1.1 first and falls back to 1.0.
    if (XR_VERSION_MINOR(ci->applicationInfo.apiVersion) > 0) return XR_ERROR_API_VERSION_UNSUPPORTED;
    auto *android = (const XrInstanceCreateInfoAndroidKHR *)ci->next;
    while (android && android->type != XR_TYPE_INSTANCE_CREATE_INFO_ANDROID_KHR)
        android = (const XrInstanceCreateInfoAndroidKHR *)android->next;
    if (!android) return XR_ERROR_VALIDATION_FAILURE;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) LOG("app enables %s", ci->enabledExtensionNames[i]);
    if (!g_hvr) {
        g_vm = (JavaVM *)android->applicationVM;
        attachThread();
        JNIEnv *env = nullptr;
        g_vm->GetEnv((void **)&env, JNI_VERSION_1_6);
        g_activity = env->NewGlobalRef((jobject)android->applicationActivity);
        static bool depthHooked;
        if (!depthHooked) {
            depthHooked = true;
            jclass cls = env->GetObjectClass(g_activity);
            jobject assets = env->NewGlobalRef(env->CallObjectMethod(
                g_activity, env->GetMethodID(cls, "getAssets", "()Landroid/content/res/AssetManager;")));
            jobject files = env->CallObjectMethod(g_activity, env->GetMethodID(cls, "getFilesDir", "()Ljava/io/File;"));
            auto path = (jstring)env->CallObjectMethod(
                files, env->GetMethodID(env->GetObjectClass(files), "getAbsolutePath", "()Ljava/lang/String;"));
            const char *chars = env->GetStringUTFChars(path, nullptr);
            hookDepth(AAssetManager_fromJava(env, assets), chars);
            env->ReleaseStringUTFChars(path, chars);
            hookDecoder(env, g_activity);
            if (!dlopen("libquest_render_bridge.so", RTLD_NOW) ||
                !hookImports("libquest_render_bridge.so", "glMapBufferRange", (void *)mapForReading))
                LOG("the render bridge's glMapBufferRange was not found");
        }
        auto setLogger = (void (*)(void (*)(const __android_log_message *)))dlsym(RTLD_DEFAULT, "__android_log_set_logger");
        g_logd = (decltype(g_logd))dlsym(RTLD_DEFAULT, "__android_log_logd_logger");
        if (setLogger && g_logd) setLogger(quietHuawei);
        loadHuaweiRuntime();
        if (!dl_iterate_phdr(hookReports, nullptr)) LOG("libvrsdk.so is not loaded yet");
        g_hvr = dlopen("libopenxr_loader_hvr.so", RTLD_NOW | RTLD_LOCAL);
        if (!g_hvr) { LOG("dlopen: %s", dlerror()); return XR_ERROR_RUNTIME_UNAVAILABLE; }
    }
    XrInstanceCreateInfoAndroidKHR a = *android;
    a.next = nullptr;
    static const char *ext[] = {XR_KHR_ANDROID_CREATE_INSTANCE_EXTENSION_NAME, XR_KHR_OPENGL_ES_ENABLE_EXTENSION_NAME};
    XrInstanceCreateInfo c = *ci;
    c.next = &a;
    c.applicationInfo.apiVersion = XR_MAKE_VERSION(1, 0, 0);
    c.enabledApiLayerCount = 0;
    c.enabledExtensionCount = 2;
    c.enabledExtensionNames = ext;
    XrResult r = REAL(xrCreateInstance)(&c, out);
    LOG("xrCreateInstance -> %d", r);
    g_instance = *out;
    return r;
}

EXPORT XrResult XRAPI_CALL xrCreateSession(XrInstance i, const XrSessionCreateInfo *ci, XrSession *out) {
    auto *app = (const XrGraphicsBindingOpenGLESAndroidKHR *)ci->next;
    while (app && app->type != XR_TYPE_GRAPHICS_BINDING_OPENGL_ES_ANDROID_KHR)
        app = (const XrGraphicsBindingOpenGLESAndroidKHR *)app->next;
    if (!app || !createRuntimeContext(*app)) return XR_ERROR_GRAPHICS_DEVICE_INVALID;
    XrGraphicsBindingOpenGLESAndroidKHR b = *app;
    b.next = nullptr;
    b.config = g_rtConfig;
    b.context = g_rtCtx;
    XrSessionCreateInfo c = *ci;
    c.next = &b;
    RtScope rt;
    XrResult r = REAL(xrCreateSession)(i, &c, out);
    LOG("xrCreateSession -> %d", r);
    if (XR_SUCCEEDED(r)) g_session = *out;
    return r;
}

EXPORT XrResult XRAPI_CALL xrDestroySession(XrSession s) {
    XrResult r;
    {
        RtScope rt;
        r = REAL(xrDestroySession)(s);
    }
    g_sessionBegun = false;
    eglDestroySurface(g_dpy, g_rtPbuf);
    eglDestroySurface(g_dpy, g_rtSurf);
    eglDestroyContext(g_dpy, g_rtCtx);
    if (g_window) ANativeWindow_release(g_window);
    g_window = nullptr;
    g_rtSurf = EGL_NO_SURFACE;
    g_rtCtx = EGL_NO_CONTEXT;
    g_session = XR_NULL_HANDLE;
    g_viewSpace = g_stageSpace = XR_NULL_HANDLE;
    g_blank = XR_NULL_HANDLE;
    g_comp = {};
    g_poseSpaces.clear();
    return r;
}

EXPORT XrResult XRAPI_CALL xrBeginSession(XrSession s, const XrSessionBeginInfo *bi) {
    if (!openWindow()) return XR_ERROR_RUNTIME_FAILURE;
    RtScope rt;
    XrResult r = REAL(xrBeginSession)(s, bi);
    LOG("xrBeginSession -> %d", r);
    g_sessionBegun = XR_SUCCEEDED(r);
    return r;
}

EXPORT XrResult XRAPI_CALL xrEndSession(XrSession s) {
    RtScope rt;
    XrResult r = REAL(xrEndSession)(s);
    LOG("xrEndSession -> %d", r);
    g_sessionBegun = false;
    return r;
}

EXPORT XrResult XRAPI_CALL xrPollEvent(XrInstance i, XrEventDataBuffer *e) {
    RtScope keep(false);
    XrResult r = REAL(xrPollEvent)(i, e);
    if (r == XR_SUCCESS) {
        if (e->type == XR_TYPE_EVENT_DATA_SESSION_STATE_CHANGED)
            LOG("session state %d", ((XrEventDataSessionStateChanged *)e)->state);
        else LOG("event %d", e->type);
    }
    // Godot only looks at the controllers' profiles after this event, which Huawei may never send.
    if (r == XR_EVENT_UNAVAILABLE && g_announceProfile) {
        g_announceProfile = false;
        auto *changed = (XrEventDataInteractionProfileChanged *)e;
        *changed = {XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED, nullptr, g_session};
        return XR_SUCCESS;
    }
    return r;
}

EXPORT XrResult XRAPI_CALL xrEnumerateEnvironmentBlendModes(XrInstance, XrSystemId, XrViewConfigurationType,
                                                            uint32_t cap, uint32_t *n, XrEnvironmentBlendMode *m) {
    *n = 1;
    if (cap) m[0] = XR_ENVIRONMENT_BLEND_MODE_OPAQUE;  // submitted as ALPHA_BLEND in xrEndFrame
    return XR_SUCCESS;
}

EXPORT XrResult XRAPI_CALL xrCreateReferenceSpace(XrSession, const XrReferenceSpaceCreateInfo *ci, XrSpace *out) {
    LOG("app reference space type %d, y %.2f", ci->referenceSpaceType, ci->poseInReferenceSpace.position.y);
    auto *s = new Space{ci->referenceSpaceType, ci->poseInReferenceSpace, XR_NULL_HANDLE};
    std::lock_guard<std::mutex> l(g_spaceLock);
    // LOCAL is the same as STAGE here, whose floor Godot needs.
    if (s->type == XR_REFERENCE_SPACE_TYPE_VIEW) s->real = makeReference(s->type, s->pose);
    else if (g_stageSpace) s->real = makeReference(XR_REFERENCE_SPACE_TYPE_STAGE, s->pose);
    g_spaces.insert(s);
    *out = (XrSpace)s;
    return XR_SUCCESS;
}

EXPORT XrResult XRAPI_CALL xrDestroySpace(XrSpace space) {
    {
        std::lock_guard<std::mutex> l(g_spaceLock);
        auto it = g_spaces.find(reinterpret_cast<Space *>(space));
        if (it != g_spaces.end()) {
            Space *s = *it;
            g_spaces.erase(it);
            XrResult r = s->real ? REAL(xrDestroySpace)(s->real) : XR_SUCCESS;
            delete s;
            return r;
        }
    }
    std::lock_guard<std::mutex> l(g_inputLock);
    g_poseSpaces.erase(std::remove_if(g_poseSpaces.begin(), g_poseSpaces.end(),
                                      [&](const PoseSpace &p) { return p.space == space; }), g_poseSpaces.end());
    return REAL(xrDestroySpace)(space);
}

EXPORT XrResult XRAPI_CALL xrGetReferenceSpaceBoundsRect(XrSession, XrReferenceSpaceType, XrExtent2Df *b) {
    *b = {0, 0};
    return XR_SPACE_BOUNDS_UNAVAILABLE;
}

EXPORT XrResult XRAPI_CALL xrLocateSpace(XrSpace space, XrSpace base, XrTime t, XrSpaceLocation *loc) {
    if (auto *v = (XrSpaceVelocity *)loc->next)
        if (v->type == XR_TYPE_SPACE_VELOCITY) v->velocityFlags = 0;  // Huawei never reports speeds
    XrSpace a = realSpace(space), b = realSpace(base);
    XrSpaceLocation own{XR_TYPE_SPACE_LOCATION};
    own.pose.orientation.w = 1;
    XrResult r = XR_SUCCESS;
    if (a && b) {
        std::lock_guard<std::mutex> l(g_inputLock);
        r = REAL(xrLocateSpace)(a, b, t, &own);
        bool hand = false;
        for (const PoseSpace &p : g_poseSpaces) {
            if (p.space != a) continue;
            hand = true;
            if (g_3dof && XR_SUCCEEDED(r)) place3Dof(p.hand, b, t, &own);
        }
        // A sleeping controller is reported as valid at the exact origin.
        const XrVector3f &x = own.pose.position;
        if (hand && !x.x && !x.y && !x.z) own.locationFlags = 0;
        // Huawei leaves out flags of the head and of the stage, whose poses are good.
        if (!hand && XR_SUCCEEDED(r))
            own.locationFlags = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT |
                                XR_SPACE_LOCATION_ORIENTATION_TRACKED_BIT | XR_SPACE_LOCATION_POSITION_TRACKED_BIT;
    }
    loc->locationFlags = own.locationFlags;
    loc->pose = own.pose;
    return r;
}

// Huawei ignores the space passed to xrLocateViews, so place the eyes from the VIEW space relation.
EXPORT XrResult XRAPI_CALL xrLocateViews(XrSession s, const XrViewLocateInfo *li, XrViewState *st, uint32_t cap,
                                         uint32_t *n, XrView *views) {
    *n = 2;
    st->viewStateFlags = 0;
    XrViewLocateInfo c = *li;
    c.next = nullptr;
    c.space = realSpace(li->space);
    if (!cap || !c.space || !g_viewSpace) return XR_SUCCESS;
    XrResult r = REAL(xrLocateViews)(s, &c, st, cap, n, views);
    st->viewStateFlags = 0;
    if (XR_FAILED(r) || cap < 2) return r;
    XrSpaceLocation head{XR_TYPE_SPACE_LOCATION};
    if (XR_FAILED(REAL(xrLocateSpace)(g_viewSpace, c.space, li->displayTime, &head)) ||
        !(head.locationFlags & XR_SPACE_LOCATION_ORIENTATION_VALID_BIT))
        return XR_SUCCESS;
    for (int e = 0; e < 2; e++) {
        XrVector3f off = rotate(head.pose.orientation, {e ? 0.0315f : -0.0315f, 0, 0});
        views[e].pose.orientation = head.pose.orientation;
        views[e].pose.position = {head.pose.position.x + off.x, head.pose.position.y + off.y, head.pose.position.z + off.z};
    }
    // Godot draws nothing without a valid position, which the glasses lack without the 6DoF kit.
    st->viewStateFlags = XR_VIEW_STATE_ORIENTATION_VALID_BIT | XR_VIEW_STATE_POSITION_VALID_BIT |
                         XR_VIEW_STATE_ORIENTATION_TRACKED_BIT | XR_VIEW_STATE_POSITION_TRACKED_BIT;
    return r;
}

// Huawei only offers GL_RGBA8; its images are filled by a raw copy, so sRGB can be offered too.
EXPORT XrResult XRAPI_CALL xrEnumerateSwapchainFormats(XrSession, uint32_t cap, uint32_t *n, int64_t *f) {
    static const int64_t formats[] = {GL_SRGB8_ALPHA8, GL_RGBA8};
    *n = 2;
    if (!cap) return XR_SUCCESS;
    if (cap < *n) return XR_ERROR_SIZE_INSUFFICIENT;
    memcpy(f, formats, sizeof(formats));
    return XR_SUCCESS;
}

EXPORT XrResult XRAPI_CALL xrCreateSwapchain(XrSession, const XrSwapchainCreateInfo *ci, XrSwapchain *out) {
    LOG("app swapchain %ux%u format 0x%llx array %u samples %u mips %u", ci->width, ci->height,
        (long long)ci->format, ci->arraySize, ci->sampleCount, ci->mipCount);
    auto *sc = new Swapchain{};
    sc->info = *ci;
    GLenum target = ci->arraySize > 1 ? GL_TEXTURE_2D_ARRAY : GL_TEXTURE_2D;
    GLint prev = 0;
    glGetIntegerv(ci->arraySize > 1 ? GL_TEXTURE_BINDING_2D_ARRAY : GL_TEXTURE_BINDING_2D, &prev);
    glGenTextures(kImages, sc->tex);
    for (GLuint t : sc->tex) {
        glBindTexture(target, t);
        if (ci->arraySize > 1)
            glTexStorage3D(target, ci->mipCount, ci->format, ci->width, ci->height, ci->arraySize);
        else
            glTexStorage2D(target, ci->mipCount, ci->format, ci->width, ci->height);
    }
    glBindTexture(target, prev);
    glFlush();
    if (GLenum e = glGetError()) LOG("app texture gl error 0x%x", e);
    *out = (XrSwapchain)sc;
    return XR_SUCCESS;
}

EXPORT XrResult XRAPI_CALL xrDestroySwapchain(XrSwapchain h) {
    auto *sc = (Swapchain *)h;
    glDeleteTextures(kImages, sc->tex);
    for (GLsync f : sc->fence)
        if (f) glDeleteSync(f);
    delete sc;
    return XR_SUCCESS;
}

EXPORT XrResult XRAPI_CALL xrEnumerateSwapchainImages(XrSwapchain h, uint32_t cap, uint32_t *n,
                                                      XrSwapchainImageBaseHeader *images) {
    auto *sc = (Swapchain *)h;
    *n = kImages;
    if (!cap) return XR_SUCCESS;
    if (cap < kImages) return XR_ERROR_SIZE_INSUFFICIENT;
    auto *out = (XrSwapchainImageOpenGLESKHR *)images;
    for (uint32_t i = 0; i < kImages; i++) out[i].image = sc->tex[i];
    return XR_SUCCESS;
}

EXPORT XrResult XRAPI_CALL xrAcquireSwapchainImage(XrSwapchain h, const XrSwapchainImageAcquireInfo *,
                                                   uint32_t *index) {
    auto *sc = (Swapchain *)h;
    *index = sc->acquired = sc->next;
    sc->next = (sc->next + 1) % kImages;
    return XR_SUCCESS;
}

EXPORT XrResult XRAPI_CALL xrWaitSwapchainImage(XrSwapchain, const XrSwapchainImageWaitInfo *) { return XR_SUCCESS; }

EXPORT XrResult XRAPI_CALL xrReleaseSwapchainImage(XrSwapchain h, const XrSwapchainImageReleaseInfo *) {
    auto *sc = (Swapchain *)h;
    GLsync &f = sc->fence[sc->acquired];
    if (f) glDeleteSync(f);
    f = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
    glFlush();
    sc->released = sc->acquired;
    return XR_SUCCESS;
}

EXPORT XrResult XRAPI_CALL xrWaitFrame(XrSession s, const XrFrameWaitInfo *, XrFrameState *state) {
    createPendingSpaces();
    RtScope keep(false);
    XrFrameWaitInfo info{XR_TYPE_FRAME_WAIT_INFO};  // Huawei rejects a NULL info struct
    XrResult r = REAL(xrWaitFrame)(s, &info, state);
    g_displayTime = state->predictedDisplayTime;
    state->shouldRender = XR_TRUE;  // Huawei reports false while it is still displaying the app
    return r;
}

EXPORT XrResult XRAPI_CALL xrBeginFrame(XrSession s, const XrFrameBeginInfo *) {
    RtScope rt;
    XrFrameBeginInfo info{XR_TYPE_FRAME_BEGIN_INFO};
    XrResult r = REAL(xrBeginFrame)(s, &info);
    g_frameBegun = XR_SUCCEEDED(r);
    static int n;
    if (r != XR_SUCCESS && n++ < 20) LOG("xrBeginFrame -> %d", r);
    return XR_SUCCESS;
}

EXPORT XrResult XRAPI_CALL xrEndFrame(XrSession s, const XrFrameEndInfo *fi) {
    if (!g_frameBegun) return XR_SUCCESS;  // rendering an unbegun frame crashes libvrsdk
    g_frameBegun = false;
    RtScope rt;
    XrCompositionLayerProjection out{XR_TYPE_COMPOSITION_LAYER_PROJECTION};
    XrCompositionLayerProjectionView views[2] = {};
    int drawable = 0;
    for (uint32_t i = 0; i < fi->layerCount; i++) {
        if (!fi->layers[i]) continue;
        XrStructureType t = fi->layers[i]->type;
        if (t == XR_TYPE_COMPOSITION_LAYER_PROJECTION || t == XR_TYPE_COMPOSITION_LAYER_QUAD) {
            drawable++;
            continue;
        }
        static std::set<int> dropped;
        if (dropped.insert(t).second) LOG("dropping layer type %d", t);
    }
    XrViewState st{XR_TYPE_VIEW_STATE};
    if (drawable) {
        out.space = g_stageSpace;
        out.viewCount = 2;
        out.views = views;
        XrViewLocateInfo li{XR_TYPE_VIEW_LOCATE_INFO};
        li.viewConfigurationType = XR_VIEW_CONFIGURATION_TYPE_PRIMARY_STEREO;
        li.displayTime = g_displayTime;
        li.space = g_stageSpace;
        XrView v[2] = {{XR_TYPE_VIEW}, {XR_TYPE_VIEW}};
        uint32_t n = 0;
        xrLocateViews(s, &li, &st, 2, &n, v);
        rt.current();  // the calls above may have rebound Huawei's context
        for (int e = 0; e < 2; e++) {
            views[e].pose = v[e].pose;
            views[e].fov = v[e].fov;
        }
    }
    if (st.viewStateFlags) {
        g_comp.init();
        g_comp.run(rt, fi, out.space, views);
    } else blankLayer(rt, out, views);
    auto *layer = (const XrCompositionLayerBaseHeader *)&out;
    XrFrameEndInfo end{XR_TYPE_FRAME_END_INFO};
    end.displayTime = g_displayTime;
    end.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_ALPHA_BLEND;  // the only mode offered
    end.layerCount = 1;
    end.layers = &layer;
    XrResult r = REAL(xrEndFrame)(s, &end);
    static long frames;
    static int errors;
    if (frames++ < 10 || frames % 600 == 0 || (r != XR_SUCCESS && errors++ < 20))
        LOG("endFrame %ld -> %d app layers %u drawn %d", frames, r, fi->layerCount, drawable);
    return XR_SUCCESS;  // Huawei returns errors yet keeps presenting
}

static XrResult XRAPI_CALL convertTimespecToTime(XrInstance, const timespec *ts, XrTime *t) {
    *t = ts->tv_sec * 1000000000LL + ts->tv_nsec;  // Huawei's XrTime is CLOCK_MONOTONIC
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL convertTimeToTimespec(XrInstance, XrTime t, timespec *ts) {
    ts->tv_sec = t / 1000000000LL;
    ts->tv_nsec = t % 1000000000LL;
    return XR_SUCCESS;
}

// The glasses' display has one fixed mode.
constexpr float kRefreshRate = 70;
static XrResult XRAPI_CALL enumerateRefreshRates(XrSession, uint32_t cap, uint32_t *n, float *rates) {
    *n = 1;
    if (cap) rates[0] = kRefreshRate;
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL getRefreshRate(XrSession, float *rate) {
    *rate = kRefreshRate;
    return XR_SUCCESS;
}
static XrResult XRAPI_CALL requestRefreshRate(XrSession, float rate) {
    LOG("app requests %.1f Hz", rate);
    return rate == 0 || rate == kRefreshRate ? XR_SUCCESS : XR_ERROR_DISPLAY_REFRESH_RATE_UNSUPPORTED_FB;
}
static XrResult XRAPI_CALL initializeLoader(const XrLoaderInitInfoBaseHeaderKHR *) { return XR_SUCCESS; }

EXPORT XrResult XRAPI_CALL xrGetInstanceProcAddr(XrInstance i, const char *name, PFN_xrVoidFunction *fn) {
#define F(n)                                         \
    if (!strcmp(name, #n)) {                         \
        *fn = reinterpret_cast<PFN_xrVoidFunction>(n); \
        return XR_SUCCESS;                           \
    }
#define G(n, impl)                                      \
    if (!strcmp(name, n)) {                             \
        *fn = reinterpret_cast<PFN_xrVoidFunction>(impl); \
        return XR_SUCCESS;                              \
    }
    G("xrInitializeLoaderKHR", initializeLoader)
    G("xrEnumerateDisplayRefreshRatesFB", enumerateRefreshRates)
    G("xrGetDisplayRefreshRateFB", getRefreshRate)
    G("xrRequestDisplayRefreshRateFB", requestRefreshRate)
    G("xrConvertTimespecTimeToTimeKHR", convertTimespecToTime)
    G("xrConvertTimeToTimespecTimeKHR", convertTimeToTimespec)
    F(xrGetInstanceProcAddr) F(xrEnumerateInstanceExtensionProperties) F(xrEnumerateApiLayerProperties)
    F(xrCreateInstance) F(xrDestroyInstance) F(xrGetInstanceProperties) F(xrResultToString) F(xrGetSystem)
    F(xrGetSystemProperties) F(xrEnumerateViewConfigurations) F(xrEnumerateViewConfigurationViews)
    F(xrStringToPath) F(xrPathToString) F(xrCreateActionSet) F(xrDestroyActionSet) F(xrCreateAction)
    F(xrDestroyAction) F(xrAttachSessionActionSets) F(xrCreateActionSpace) F(xrSyncActions)
    F(xrGetActionStateBoolean) F(xrGetActionStateFloat) F(xrGetActionStateVector2f)
    F(xrApplyHapticFeedback) F(xrStopHapticFeedback) F(xrRequestExitSession)
    F(xrSuggestInteractionProfileBindings) F(xrGetCurrentInteractionProfile) F(xrCreateSession)
    F(xrDestroySession) F(xrBeginSession) F(xrEndSession) F(xrPollEvent) F(xrEnumerateEnvironmentBlendModes)
    F(xrEnumerateReferenceSpaces) F(xrCreateReferenceSpace) F(xrDestroySpace) F(xrGetReferenceSpaceBoundsRect)
    F(xrLocateSpace) F(xrLocateViews) F(xrEnumerateSwapchainFormats) F(xrCreateSwapchain) F(xrDestroySwapchain)
    F(xrEnumerateSwapchainImages) F(xrAcquireSwapchainImage) F(xrWaitSwapchainImage)
    F(xrReleaseSwapchainImage) F(xrWaitFrame) F(xrBeginFrame) F(xrEndFrame)
    *fn = nullptr;
    XrResult r = XR_ERROR_FUNCTION_UNSUPPORTED;
    if (i && !strcmp(name, "xrGetOpenGLESGraphicsRequirementsKHR")) r = REAL(xrGetInstanceProcAddr)(i, name, fn);
    if (XR_FAILED(r)) LOG("app asked for unsupported %s", name);
    return r;
}
