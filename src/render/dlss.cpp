#include "app/crash_report.h"
#include "app/package_paths.h"
#include "render/dlss.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <map>
#include <mutex>
#include <stdexcept>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d12.h>
#include <nvsdk_ngx_helpers.h>
#include <nvsdk_ngx_helpers_d3d.h>
#endif

namespace sgt::host
{
#ifdef _WIN32
namespace
{
using Callback = bool(SDLCALL*)(void*, void*, void**, Uint32, void*);
using NativeDevice = void*(SDLCALL*)(SDL_GPUDevice*);
using NativeCompute = bool(SDLCALL*)(SDL_GPUCommandBuffer*, SDL_GPUTexture**, Uint32, Callback,
                                     void*);

void check(NVSDK_NGX_Result result, const char* operation)
{
    if (NVSDK_NGX_FAILED(result))
    {
        char message[160];
        std::snprintf(message, sizeof(message), "%s (NGX 0x%08x)", operation, unsigned(result));
        throw std::runtime_error(message);
    }
}

struct Context
{
    SDL_GPUDevice* gpu;
    ID3D12Device* device = nullptr;
    NativeCompute compute = nullptr;
    NVSDK_NGX_Parameter* parameters = nullptr;
    bool initialized = false;

    explicit Context(SDL_GPUDevice* d) : gpu(d)
    {
        auto* module = GetModuleHandleW(L"SDL3.dll");
        auto get_device =
            reinterpret_cast<NativeDevice>(GetProcAddress(module, "SDL_SGT_GetD3D12Device_v1"));
        compute =
            reinterpret_cast<NativeCompute>(GetProcAddress(module, "SDL_SGT_RunD3D12Compute_v1"));
        if (!get_device || !compute)
            throw std::runtime_error(
                "SDL native bridge unavailable; rebuild SDL with tools/build-sdl.ps1");
        device = static_cast<ID3D12Device*>(get_device(d));
        if (!device)
            throw std::runtime_error("DLSS Super Resolution requires the Direct3D 12 backend");
        const auto path = cache_directory() / L"NGX";
        const wchar_t* search = cache_directory().c_str();
        NVSDK_NGX_FeatureCommonInfo features{};
        features.PathListInfo = {&search, 1};
        std::filesystem::create_directories(path);
        check(NVSDK_NGX_D3D12_Init_with_ProjectID("174365cb-2984-4be9-9cba-26cafb77e4b7",
                                                  NVSDK_NGX_ENGINE_TYPE_CUSTOM, "1.0", path.c_str(),
                                                  device, &features),
              "NGX initialization failed");
        initialized = true;
        try
        {
            check(NVSDK_NGX_D3D12_GetCapabilityParameters(&parameters),
                  "NGX capability query failed");
            int available = 0;
            check(parameters->Get(NVSDK_NGX_Parameter_SuperSampling_Available, &available),
                  "NGX support query failed");
            if (!available)
                throw std::runtime_error("DLSS is unavailable on this GPU/driver");
        }
        catch (...)
        {
            if (parameters)
                NVSDK_NGX_D3D12_DestroyParameters(parameters);
            NVSDK_NGX_D3D12_Shutdown1(device);
            throw;
        }
    }

    ~Context()
    {
        SDL_WaitForGPUIdle(gpu);
        if (parameters)
            NVSDK_NGX_D3D12_DestroyParameters(parameters);
        if (initialized)
            NVSDK_NGX_D3D12_Shutdown1(device);
    }
};

std::mutex& contexts_mutex()
{
    static std::mutex mutex;
    return mutex;
}

std::map<SDL_GPUDevice*, std::shared_ptr<Context>>& retained_contexts()
{
    static std::map<SDL_GPUDevice*, std::shared_ptr<Context>> contexts;
    return contexts;
}

std::shared_ptr<Context> context(SDL_GPUDevice* device)
{
    std::lock_guard<std::mutex> lock(contexts_mutex());
    auto& contexts = retained_contexts();
    auto found = contexts.find(device);
    if (found != contexts.end() && found->second)
        return found->second;
    auto created = std::make_shared<Context>(device);
    contexts[device] = created;
    return created;
}

float halton(unsigned n, unsigned base)
{
    float fraction = 1, value = 0;
    while (n)
    {
        fraction /= base;
        value += fraction * (n % base);
        n /= base;
    }
    return value;
}
} // namespace
#endif
struct Dlss::Impl
{
    int width, height;
    bool enabled = false, reset_history = true;
    unsigned frame = 0, phases = 8;
    Uint64 last_time = 0;
#ifdef _WIN32
    std::shared_ptr<Context> context;
    NVSDK_NGX_Handle* handle = nullptr;
    NVSDK_NGX_PerfQuality_Value quality = NVSDK_NGX_PerfQuality_Value_MaxQuality;
    bool hdr = false, reversed_depth = false;

    ~Impl()
    {
        if (handle)
        {
            SDL_WaitForGPUIdle(context->gpu);
            NVSDK_NGX_D3D12_ReleaseFeature(handle);
        }
    }

    static bool SDLCALL create(void*, void* command, void**, Uint32, void* userdata)
    {
        auto& p = *static_cast<Impl*>(userdata);
        NVSDK_NGX_DLSS_Create_Params options{};
        options.Feature.InWidth = p.width;
        options.Feature.InHeight = p.height;
        options.Feature.InTargetWidth = p.output_width;
        options.Feature.InTargetHeight = p.output_height;
        options.Feature.InPerfQualityValue = p.quality;
        options.InFeatureCreateFlags = NVSDK_NGX_DLSS_Feature_Flags_MVLowRes |
                                       NVSDK_NGX_DLSS_Feature_Flags_AutoExposure |
                                       (p.hdr ? NVSDK_NGX_DLSS_Feature_Flags_IsHDR : 0) |
                                       (p.reversed_depth ? NVSDK_NGX_DLSS_Feature_Flags_DepthInverted : 0);
        // SDK defaults choose NVIDIA's recommended transformer model per mode.
        const auto result =
            NGX_D3D12_CREATE_DLSS_EXT(static_cast<ID3D12GraphicsCommandList*>(command), 1, 1,
                                      &p.handle, p.context->parameters, &options);
        if (NVSDK_NGX_FAILED(result))
            std::printf("DLSS feature creation failed: NGX 0x%08x.\n", unsigned(result));
        return NVSDK_NGX_SUCCEED(result);
    }

    int output_width = 0, output_height = 0;

    struct Evaluation
    {
        Impl* impl;
        std::array<float, 2> jitter;
        float delta_ms;
    };

    static bool SDLCALL evaluate(void*, void* command, void** textures, Uint32, void* userdata)
    {
        const auto& frame = *static_cast<Evaluation*>(userdata);
        auto& p = *frame.impl;
        NVSDK_NGX_D3D12_DLSS_Eval_Params options{};
        options.Feature.pInColor = static_cast<ID3D12Resource*>(textures[0]);
        options.pInDepth = static_cast<ID3D12Resource*>(textures[1]);
        options.pInMotionVectors = static_cast<ID3D12Resource*>(textures[2]);
        options.pInBiasCurrentColorMask = static_cast<ID3D12Resource*>(textures[3]);
        options.Feature.pInOutput = static_cast<ID3D12Resource*>(textures[4]);
        options.InJitterOffsetX = frame.jitter[0];
        options.InJitterOffsetY = frame.jitter[1];
        options.InRenderSubrectDimensions = {unsigned(p.width), unsigned(p.height)};
        options.InMVScaleX = options.InMVScaleY = 1;
        options.InReset = p.reset_history ? 1 : 0;
        options.InPreExposure = options.InExposureScale = 1;
        options.InFrameTimeDeltaInMsec = frame.delta_ms;
        const auto result =
            NGX_D3D12_EVALUATE_DLSS_EXT(static_cast<ID3D12GraphicsCommandList*>(command), p.handle,
                                        p.context->parameters, &options);
        if (NVSDK_NGX_FAILED(result))
            std::printf("DLSS evaluation failed: NGX 0x%08x; using spatial fallback.\n",
                        unsigned(result));
        return NVSDK_NGX_SUCCEED(result);
    }
#endif
};

Dlss::Dlss(SDL_GPUDevice* device, int output_width, int output_height, bool hdr,
           const std::string& mode, bool reversed_depth)
    : impl_(std::make_unique<Impl>())
{
    auto& p = *impl_;
    p.width = output_width;
    p.height = output_height;
#ifdef _WIN32
    try
    {
        p.context = context(device);
        p.hdr = hdr;
        p.reversed_depth = reversed_depth;
        p.output_width = output_width;
        p.output_height = output_height;
        p.quality = mode == "dlaa"               ? NVSDK_NGX_PerfQuality_Value_DLAA
                    : mode == "balanced"         ? NVSDK_NGX_PerfQuality_Value_Balanced
                    : mode == "performance"      ? NVSDK_NGX_PerfQuality_Value_MaxPerf
                    : mode == "ultra_performance" ? NVSDK_NGX_PerfQuality_Value_UltraPerformance
                                                  : NVSDK_NGX_PerfQuality_Value_MaxQuality;
        unsigned width = 0, height = 0, max_w, max_h, min_w, min_h;
        float sharpness;
        check(NGX_DLSS_GET_OPTIMAL_SETTINGS(p.context->parameters, output_width, output_height,
                                            p.quality, &width, &height, &max_w, &max_h, &min_w,
                                            &min_h, &sharpness),
              "DLSS optimal resolution query failed");
        if (!width || !height || width > unsigned(output_width) || height > unsigned(output_height))
            throw std::runtime_error("DLSS returned an invalid render resolution");
        p.width = int(width);
        p.height = int(height);
        p.phases = unsigned(std::max(
            8.f, std::ceil(8.f * float(output_width * output_width) / float(width * width))));
        auto* command = SDL_AcquireGPUCommandBuffer(device);
        if (!command)
            throw std::runtime_error(SDL_GetError());
        const bool ok = p.context->compute(command, nullptr, 0, Impl::create, &p);
        auto* fence = SDL_SubmitGPUCommandBufferAndAcquireFence(command);
        if (!fence)
            throw std::runtime_error(SDL_GetError());
        // Poll the timeline fence without holding SDL's submit lock so background
        // DLSS initialization never stalls the main render loop's submissions.
        while (!SDL_QueryGPUFence(device, fence))
            SDL_Delay(1);
        SDL_ReleaseGPUFence(device, fence);
        if (!ok)
            throw std::runtime_error("NGX could not create DLSS Super Resolution");
        p.enabled = true;
        std::printf("DLSS %s: %dx%d -> %dx%d, %u jitter phases, auto exposure, UI excluded.\n",
                    mode.c_str(), p.width, p.height, output_width, output_height, p.phases);
        char milestone[160]{};
        std::snprintf(milestone, sizeof(milestone), "DLSS %s ready: %dx%d -> %dx%d",
                      mode.c_str(), p.width, p.height, output_width, output_height);
        crash_context(milestone);
    }
    catch (const std::exception& error)
    {
        p.width = output_width;
        p.height = output_height;
        std::printf("DLSS unavailable: %s. Using configured FXAA/native rendering.\n",
                    error.what());
        char milestone[192]{};
        std::snprintf(milestone, sizeof(milestone), "DLSS unavailable: %.150s", error.what());
        crash_context(milestone);
    }
#else
    (void)device;
    (void)hdr;
    (void)reversed_depth;
    (void)mode;
#endif
}

Dlss::~Dlss() = default;

bool Dlss::active() const
{
    return impl_->enabled;
}

int Dlss::render_width() const
{
    return impl_->width;
}

int Dlss::render_height() const
{
    return impl_->height;
}

std::array<float, 2> Dlss::jitter()
{
#ifdef _WIN32
    if (impl_->enabled)
    {
        const unsigned index = impl_->frame++ % impl_->phases + 1;
        return {halton(index, 2) - .5f, halton(index, 3) - .5f};
    }
#endif
    return {};
}

void Dlss::reset()
{
    impl_->reset_history = true;
    impl_->frame = 0;
    impl_->last_time = 0;
}

bool Dlss::evaluate(SDL_GPUCommandBuffer* command, SDL_GPUTexture* color, SDL_GPUTexture* depth,
                    SDL_GPUTexture* motion, SDL_GPUTexture* bias, SDL_GPUTexture* output,
                    const std::array<float, 2>& jitter)
{
#ifdef _WIN32
    auto& p = *impl_;
    if (!p.enabled)
        return false;
    const auto now = SDL_GetTicksNS();
    const float delta = p.last_time ? float(double(now - p.last_time) / 1000000) : 16.666667f;
    Impl::Evaluation evaluation{&p, jitter, std::clamp(delta, .1f, 1000.f)};
    SDL_GPUTexture* textures[]{color, depth, motion, bias, output};
    const bool ok = p.context->compute(command, textures, 5, Impl::evaluate, &evaluation);
    p.reset_history = !ok;
    p.last_time = now;
    // Stop using a failing feature. The scene restores unjittered native rendering.
    if (!ok)
        p.enabled = false;
    return ok;
#else
    (void)command;
    (void)color;
    (void)depth;
    (void)motion;
    (void)bias;
    (void)output;
    (void)jitter;
    return false;
#endif
}

void Dlss::shutdown_device(SDL_GPUDevice* device)
{
#ifdef _WIN32
    if (!device)
        return;
    std::shared_ptr<Context> removed;
    {
        std::lock_guard<std::mutex> lock(contexts_mutex());
        auto& contexts = retained_contexts();
        if (auto it = contexts.find(device); it != contexts.end())
        {
            removed = std::move(it->second);
            contexts.erase(it);
        }
    }
#else
    (void)device;
#endif
}
} // namespace sgt::host
