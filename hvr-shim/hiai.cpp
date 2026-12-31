// The program the shim starts to run one depth model on the Kirin NPU (packaged as libthru3d_hiai.so so that Android
// unpacks it). A process of its own, because inside the app the phone's libai_client.so rejects the input buffers. The
// graph recipe and its ONNX weights are compiled on the phone by arctrl's HiAiIrGraphBuilder; model loading and running
// follow arctrl's hiai_depth_backend.cpp. Built with -Dhiai=t3ai -Dge=t3, against the private copies of the DDK that
// hiai_private.py makes.
//   libthru3d_hiai.so <directory> <name> <width> <height>
// Standard input is a socket: one byte 'k' once the model is ready, then for each float CHW picture read from it, 'k'
// and the float HxW depth map written back. It ends when the other side closes.
#include "HiAiModelManagerService.h"
#include "hiai_ir_graph_builder.h"
#include <android/log.h>
#include <dlfcn.h>
#include <sys/socket.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "HvrHiai", __VA_ARGS__)

namespace {

bool readFile(const std::string &path, std::vector<uint8_t> &out) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in || in.tellg() <= 0) return false;
    out.resize((size_t)in.tellg());
    in.seekg(0);
    return (bool)in.read((char *)out.data(), (std::streamsize)out.size());
}

struct Model {
    std::string name;
    std::vector<uint8_t> data;
    std::shared_ptr<hiai::AiModelMngerClient> client = std::make_shared<hiai::AiModelMngerClient>();
    std::vector<std::shared_ptr<hiai::AiTensor>> inputs, outputs;
    hiai::AiContext context;
};

bool load(Model &m) {
    auto desc = std::make_shared<hiai::AiModelDescription>(m.name, hiai::AiModelDescription_Frequency_HIGH,
        hiai::HIAI_FRAMEWORK_NONE, hiai::HIAI_MODELTYPE_OFFLINE, hiai::AiModelDescription_DeviceType_NPU);
    if (desc->SetModelBuffer(m.data.data(), (uint32_t)m.data.size()) != hiai::AI_SUCCESS) return false;
    std::vector<std::shared_ptr<hiai::AiModelDescription>> descs{desc};
    return m.client->Load(descs) == hiai::AI_SUCCESS;
}

// <name>.blob and <name>.onnx are in directory; the compiled model is cached there. Returns null on failure.
Model *create(const char *directory, const char *name, int width, int height) {
    try {
        auto m = std::make_unique<Model>();
        m->name = name;
        const std::string base = std::string(directory) + "/" + name, cache = base + ".v2.om";  // the number goes up when the DDK libraries change
        if (m->client->Init(nullptr) != hiai::AI_SUCCESS) { LOG("%s: no HiAI model manager", name); return nullptr; }
        const bool cached = readFile(cache, m->data);
        if (!cached || !load(*m)) {
            std::vector<uint8_t> blob;
            if (!readFile(base + ".blob", blob)) { LOG("%s: no recipe", name); return nullptr; }
            arctrl::HiAiIrGraphBuilder builder;
            m->data = builder.buildFromBlob(blob.data(), blob.size(), base + ".onnx").data;
            if (!load(*m)) { LOG("%s: the compiled model does not load", name); return nullptr; }
            std::ofstream(cache, std::ios::binary).write((const char *)m->data.data(), (std::streamsize)m->data.size());
        }
        std::vector<hiai::TensorDimension> in, out;
        if (m->client->GetModelIOTensorDim(m->name, in, out) != hiai::AI_SUCCESS || in.size() != 1 || out.size() != 1) {
            LOG("%s: unexpected inputs or outputs", name);
            return nullptr;
        }
        auto input = std::make_shared<hiai::AiTensor>(), output = std::make_shared<hiai::AiTensor>();
        const size_t plane = (size_t)width * height * sizeof(float);
        if (input->Init(&in[0]) != hiai::AI_SUCCESS || output->Init(&out[0]) != hiai::AI_SUCCESS ||
            input->GetSize() != plane * 3 || output->GetSize() != plane) {
            LOG("%s: tensor sizes do not match %dx%d", name, width, height);
            return nullptr;
        }
        m->inputs = {input};
        m->outputs = {output};
        m->context.AddPara("model_name", m->name);
        LOG("%s ready on the NPU (%s, %zu bytes)", name, cached ? "cached" : "compiled", m->data.size());
        return m.release();
    } catch (const std::exception &error) {
        LOG("%s: %s", name, error.what());
        return nullptr;
    }
}

bool transfer(bool sending, void *data, size_t size) {
    for (char *p = (char *)data; size;) {
        const ssize_t n = sending ? send(0, p, size, MSG_NOSIGNAL) : recv(0, p, size, 0);
        if (n <= 0) return false;
        p += n;
        size -= (size_t)n;
    }
    return true;
}

}  // namespace

// The DDK opens the phone's AI client by its path in /vendor, which a program run from an app may not load. Such loads
// go through the loader that Android has for vendor libraries instead. Defined here, this comes before libdl's own.
extern "C" __attribute__((visibility("default"))) void *dlopen(const char *name, int flags) {
    static auto *real = (void *(*)(const char *, int))dlsym(RTLD_NEXT, "dlopen");
    if (name && !strncmp(name, "/vendor/", 8)) {
        static void *support = real("libvndksupport.so", RTLD_NOW);
        static auto load = support ? (void *(*)(const char *, int))dlsym(support, "android_load_sphal_library") : nullptr;
        if (load) return load(strrchr(name, '/') + 1, flags);
    }
    return real(name, flags);
}

int main(int argc, char **argv) {
    if (argc != 5) return 2;
    Model *m = create(argv[1], argv[2], atoi(argv[3]), atoi(argv[4]));
    char ok = 'k';
    if (!m || !transfer(true, &ok, 1)) return 1;
    while (transfer(false, m->inputs[0]->GetBuffer(), m->inputs[0]->GetSize())) {
        int32_t stamp = -1;
        const hiai::AIStatus status = m->client->Process(m->context, m->inputs, m->outputs, 2000, stamp);
        if (status != hiai::AI_SUCCESS) { LOG("%s: run failed %d", m->name.c_str(), (int)status); return 1; }
        if (!transfer(true, &ok, 1) || !transfer(true, m->outputs[0]->GetBuffer(), m->outputs[0]->GetSize())) break;
    }
    return 0;
}
