// Runs Thru3D's video depth models on the Kirin NPU. libquest_rvm keeps doing everything around the model (black bar
// handling before it, smoothing after it); only its MNN inference is answered by libthru3d_hiai.so, while the app's
// "Depth model runs on" setting says NPU (depth_backend.gd). Any failure leaves the call to MNN.
#include "depth.h"
#include <android/asset_manager.h>
#include <android/log.h>
#include <dlfcn.h>
#include <link.h>
#include <signal.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <cstdlib>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <sys/stat.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "HvrShim", __VA_ARGS__)

namespace {

// Thru3D runs each of its two video models at 384x224 (depth on the GPU) or 320x192 (depth on the CPU); the NPU serves
// either setting. A model is told from the others by the size of the APK's MNN file and of its input.
struct Model {
    const char *name;
    size_t mnnBytes;
    int width, height;
    int helper = -1;  // the socket to the process that runs it on the NPU
    pid_t pid = 0;
    bool failed = false;
    double total = 0;
    int runs = 0;
    std::mutex busy;
};
Model g_models[] = {{"thru3d-384", 3556744, 384, 224}, {"thru3d-320", 3556744, 320, 192},
                    {"zipdepth-384", 12794216, 384, 224}, {"zipdepth-320", 12794216, 320, 192}};

AAssetManager *g_assets;
std::string g_dir, g_settings;
std::mutex g_lock;
std::map<void *, size_t> g_interpreters;  // the MNN size of each depth model loaded

void *(*g_fromBuffer)(const void *, size_t);
int (*g_runSession)(void *, void *);
bool (*g_fromHost)(void *, const void *);
bool (*g_toHost)(const void *, void *);
int (*g_tensorBytes)(const void *);

thread_local const void *t_input;  // the host tensor of the last upload
thread_local std::vector<float> t_depth;
thread_local bool t_ready;

// MNN::Tensor begins with its halide_buffer_t: device, interface, host.
float *hostOf(const void *tensor) { return (float *)((const void *const *)tensor)[2]; }

bool extract(const std::string &file, bool &changed) {
    AAsset *asset = AAssetManager_open(g_assets, ("hiai/" + file).c_str(), AASSET_MODE_STREAMING);
    if (!asset) return false;
    const std::string path = g_dir + "/" + file;
    long have = -1;
    if (FILE *f = fopen(path.c_str(), "rb")) {
        fseek(f, 0, SEEK_END);
        have = ftell(f);
        fclose(f);
    }
    bool good = have == AAsset_getLength(asset);
    if (!good) {
        changed = true;
        if (FILE *f = fopen(path.c_str(), "wb")) {
            std::vector<char> block(1 << 20);
            int n;
            while ((n = AAsset_read(asset, block.data(), block.size())) > 0 && fwrite(block.data(), 1, n, f) == (size_t)n) {}
            good = fclose(f) == 0 && n == 0;
        }
    }
    AAsset_close(asset);
    return good;
}

// NPU unless the app's settings file says GPU or CPU. The file is read again whenever the app rewrites it.
bool npuChosen() {
    static std::mutex lock;
    static struct stat seen;
    static bool chosen = true;
    std::lock_guard<std::mutex> guard(lock);
    struct stat now{};
    if (stat(g_settings.c_str(), &now)) return true;
    if (now.st_ino == seen.st_ino && now.st_size == seen.st_size && now.st_mtim.tv_sec == seen.st_mtim.tv_sec &&
        now.st_mtim.tv_nsec == seen.st_mtim.tv_nsec)
        return chosen;
    FILE *f = fopen(g_settings.c_str(), "r");
    if (!f) return chosen;
    seen = now;
    chosen = true;
    char line[256];
    while (fgets(line, sizeof(line), f))
        if (!strncmp(line, "depth_backend=", 14)) chosen = strstr(line, "\"npu\"");
    fclose(f);
    return chosen;
}

bool transfer(int socket, bool sending, void *data, size_t size) {
    for (char *p = (char *)data; size;) {
        const ssize_t n = sending ? send(socket, p, size, MSG_NOSIGNAL) : recv(socket, p, size, 0);
        if (n <= 0) return false;
        p += n;
        size -= (size_t)n;
    }
    return true;
}

void stop(Model &m) {
    if (m.helper >= 0) close(m.helper);
    if (m.pid > 0) { kill(m.pid, SIGKILL); waitpid(m.pid, nullptr, 0); }
    m.helper = -1;
    m.pid = 0;
    m.failed = true;
}

// Starts hiai.cpp's program, which sits with the other libraries of the APK.
bool start(Model &m) {
    Dl_info own{};
    if (!dladdr((const void *)&start, &own) || !own.dli_fname) return false;
    std::string libs = own.dli_fname;
    libs.resize(libs.rfind('/'));
    const std::string program = libs + "/libthru3d_hiai.so", path = "LD_LIBRARY_PATH=" + libs;
    const std::string width = std::to_string(m.width), height = std::to_string(m.height);
    char *const argv[] = {(char *)program.c_str(), (char *)g_dir.c_str(), (char *)m.name, (char *)width.c_str(),
                          (char *)height.c_str(), nullptr};
    std::vector<char *> env;
    for (char **e = environ; *e; e++)
        if (strncmp(*e, "LD_LIBRARY_PATH=", 16)) env.push_back(*e);
    env.push_back((char *)path.c_str());
    env.push_back(nullptr);
    int ends[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends)) return false;
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, ends[1], 0);
    const int error = posix_spawn(&m.pid, program.c_str(), &actions, nullptr, argv, env.data());
    posix_spawn_file_actions_destroy(&actions);
    close(ends[1]);
    m.helper = ends[0];
    if (error) { LOG("HiAI: cannot start the helper: %s", strerror(error)); m.pid = 0; return false; }
    // The first start of a model compiles it, which takes a second or so.
    const timeval wait{20, 0}, later{3, 0};
    setsockopt(m.helper, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
    char ok = 0;
    if (!transfer(m.helper, false, &ok, 1)) { LOG("HiAI: %s did not start", m.name); return false; }
    setsockopt(m.helper, SOL_SOCKET, SO_RCVTIMEO, &later, sizeof(later));
    return true;
}

bool prepare(Model &m) {
    if (m.helper >= 0 || m.failed) return !m.failed;
    mkdir(g_dir.c_str(), 0700);
    bool changed = false;
    if (!extract(std::string(m.name) + ".blob", changed) || !extract(std::string(m.name) + ".onnx", changed)) {
        LOG("HiAI: %s is not in the APK", m.name);
        m.failed = true;
        return false;
    }
    if (changed) unlink((g_dir + "/" + m.name + ".v2.om").c_str());
    if (!start(m)) { stop(m); return false; }
    return true;
}

bool run(Model &m, const float *rgb, float *depth) {
    const size_t plane = (size_t)m.width * m.height * sizeof(float);
    char ok = 0;
    if (transfer(m.helper, true, (void *)rgb, plane * 3) && transfer(m.helper, false, &ok, 1) &&
        transfer(m.helper, false, depth, plane))
        return true;
    LOG("HiAI: %s stopped; back to MNN", m.name);
    stop(m);
    return false;
}

void *fromBuffer(const void *data, size_t bytes) {
    void *net = g_fromBuffer(data, bytes);
    std::lock_guard<std::mutex> guard(g_lock);
    g_interpreters.erase(net);
    for (Model &m : g_models)
        if (net && bytes == m.mnnBytes) g_interpreters[net] = bytes;
    return net;
}

bool fromHost(void *tensor, const void *host) {
    t_input = host;
    return g_fromHost(tensor, host);
}

int runSession(void *net, void *session) {
    t_ready = false;
    Model *m = nullptr;
    const int input = t_input ? g_tensorBytes(t_input) : 0;
    {
        std::lock_guard<std::mutex> guard(g_lock);
        const auto it = g_interpreters.find(net);
        for (Model &each : g_models)
            if (it != g_interpreters.end() && it->second == each.mnnBytes && input == 3 * each.width * each.height * (int)sizeof(float))
                m = &each;
    }
    timespec start{}, end{};
    clock_gettime(CLOCK_MONOTONIC, &start);
    if (m && npuChosen()) {
        std::lock_guard<std::mutex> guard(m->busy);
        if (prepare(*m)) {
            t_depth.resize((size_t)m->width * m->height);
            clock_gettime(CLOCK_MONOTONIC, &start);
            t_ready = run(*m, hostOf(t_input), t_depth.data());
        }
    }
    const int result = t_ready ? 0 : g_runSession(net, session);
    if (m) {
        clock_gettime(CLOCK_MONOTONIC, &end);
        std::lock_guard<std::mutex> guard(g_lock);
        m->total += (end.tv_sec - start.tv_sec) * 1e3 + (end.tv_nsec - start.tv_nsec) / 1e6;
        if (++m->runs == 100) {
            // For MNN this is only the time to queue the work; the wait for the GPU comes with the readback.
            LOG("depth %s on %s: %.1f ms a frame", m->name, t_ready ? "NPU" : "MNN", m->total / m->runs);
            m->total = m->runs = 0;
        }
    }
    return result;
}

bool toHost(const void *tensor, void *host) {
    if (!t_ready || g_tensorBytes(host) != (int)(t_depth.size() * sizeof(float))) return g_toHost(tensor, host);
    t_ready = false;
    memcpy(hostOf(host), t_depth.data(), t_depth.size() * sizeof(float));
    return true;
}

struct Hook {
    const char *symbol;
    void *mine;
    void **real;
};
const Hook kHooks[] = {
    {"_ZN3MNN11Interpreter16createFromBufferEPKvm", (void *)fromBuffer, (void **)&g_fromBuffer},
    {"_ZNK3MNN11Interpreter10runSessionEPNS_7SessionE", (void *)runSession, (void **)&g_runSession},
    {"_ZN3MNN6Tensor18copyFromHostTensorEPKS0_", (void *)fromHost, (void **)&g_fromHost},
    {"_ZNK3MNN6Tensor16copyToHostTensorEPS0_", (void *)toHost, (void **)&g_toHost},
};

}  // namespace

bool hookImports(const char *library, const char *symbol, void *mine) {
    struct Want { const char *library, *symbol; void *mine; bool done; } want{library, symbol, mine, false};
    dl_iterate_phdr([](dl_phdr_info *info, size_t, void *arg) {
        auto &want = *(Want *)arg;
        if (!info->dlpi_name || !strstr(info->dlpi_name, want.library)) return 0;
        const ElfW(Sym) *sym = nullptr;
        const char *str = nullptr;
        const ElfW(Rela) *rel = nullptr;
        size_t relSize = 0;
        for (int i = 0; i < info->dlpi_phnum; i++) {
            if (info->dlpi_phdr[i].p_type != PT_DYNAMIC) continue;
            for (auto *d = (const ElfW(Dyn) *)(info->dlpi_addr + info->dlpi_phdr[i].p_vaddr); d->d_tag; d++) {
                if (d->d_tag == DT_SYMTAB) sym = (const ElfW(Sym) *)(info->dlpi_addr + d->d_un.d_ptr);
                if (d->d_tag == DT_STRTAB) str = (const char *)(info->dlpi_addr + d->d_un.d_ptr);
                if (d->d_tag == DT_JMPREL) rel = (const ElfW(Rela) *)(info->dlpi_addr + d->d_un.d_ptr);
                if (d->d_tag == DT_PLTRELSZ) relSize = d->d_un.d_val;
            }
        }
        const size_t page = sysconf(_SC_PAGESIZE);
        for (size_t i = 0; sym && str && rel && i < relSize / sizeof(*rel); i++) {
            if (strcmp(str + sym[ELF64_R_SYM(rel[i].r_info)].st_name, want.symbol)) continue;
            auto **slot = (void **)(info->dlpi_addr + rel[i].r_offset);
            if (mprotect((void *)((uintptr_t)slot & ~(page - 1)), page, PROT_READ | PROT_WRITE)) continue;
            *slot = want.mine;
            want.done = true;
        }
        return 1;
    }, &want);
    return want.done;
}

void hookDepth(AAssetManager *assets, const char *filesDir) {
    g_assets = assets;
    g_dir = std::string(filesDir) + "/hiai";
    g_settings = std::string(filesDir) + "/player_settings.cfg";  // Godot's user://
    void *lib = dlopen("libquest_rvm.so", RTLD_NOW);
    if (!lib) { LOG("dlopen: %s", dlerror()); return; }
    g_tensorBytes = (decltype(g_tensorBytes))dlsym(lib, "_ZNK3MNN6Tensor4sizeEv");
    bool good = g_tensorBytes;
    for (const Hook &h : kHooks) good = good && (*h.real = dlsym(lib, h.symbol));
    for (const Hook &h : kHooks) good = good && hookImports("libquest_rvm.so", h.symbol, h.mine);
    if (!good) LOG("HiAI: the depth runtime's MNN calls were not found");
}
