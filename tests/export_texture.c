#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <webgpu/webgpu.h>
#include <webgpu/wgpu.h>

#include "native.h"

static int gpu_errors;

static void on_adapter(WGPURequestAdapterStatus status, WGPUAdapter adapter, WGPUStringView message, void *out, void *unused) {
    (void)status, (void)message, (void)unused;
    *(WGPUAdapter *)out = adapter;
}

static void on_device(WGPURequestDeviceStatus status, WGPUDevice device, WGPUStringView message, void *out, void *unused) {
    (void)status, (void)message, (void)unused;
    *(WGPUDevice *)out = device;
}

static void on_error(WGPUDevice const *device, WGPUErrorType type, WGPUStringView message, void *u1, void *u2) {
    (void)device, (void)type, (void)u1, (void)u2;
    fprintf(stderr, "wgpu error: %.*s\n", (int)message.length, message.data);
    gpu_errors++;
}

static WGPUDevice open_device(WGPUInstance instance, WGPUBackendType backend) {
    WGPUAdapter adapter = NULL;
    WGPURequestAdapterOptions options = WGPU_REQUEST_ADAPTER_OPTIONS_INIT;
    options.backendType = backend;
    WGPURequestAdapterCallbackInfo adapter_cb = WGPU_REQUEST_ADAPTER_CALLBACK_INFO_INIT;
    adapter_cb.mode = WGPUCallbackMode_AllowSpontaneous;
    adapter_cb.callback = on_adapter;
    adapter_cb.userdata1 = &adapter;
    wgpuInstanceRequestAdapter(instance, &options, adapter_cb);
    if (!adapter) return NULL;

    WGPUDevice device = NULL;
    WGPUDeviceDescriptor desc = WGPU_DEVICE_DESCRIPTOR_INIT;
    desc.uncapturedErrorCallbackInfo.callback = on_error;
    WGPURequestDeviceCallbackInfo device_cb = WGPU_REQUEST_DEVICE_CALLBACK_INFO_INIT;
    device_cb.mode = WGPUCallbackMode_AllowSpontaneous;
    device_cb.callback = on_device;
    device_cb.userdata1 = &device;
    WGPULimits limits = WGPU_LIMITS_INIT;
    if (wgpuAdapterGetLimits(adapter, &limits) == WGPUStatus_Success) desc.requiredLimits = &limits;
    wgpuAdapterRequestDevice(adapter, &desc, device_cb);
    wgpuAdapterRelease(adapter);
    return device;
}

static void exports_a_shareable_texture(WGPUDevice device) {
    int fd = -1;
    uint64_t size = 0;
    uint8_t uuid[16] = {0};
    WGPUTexture texture = wgpuDeviceCreateExportableTexture(device, 64, 64, &fd, &size, uuid);
    CHECK(texture != NULL);
    CHECK(fd >= 0);
    CHECK(fcntl(fd, F_GETFD) != -1);
    CHECK(size >= 64 * 64 * 4);
    static const uint8_t zero[16];
    CHECK(memcmp(uuid, zero, sizeof uuid) != 0);
    if (!texture) return;

    CHECK(wgpuTextureGetWidth(texture) == 64);
    CHECK(wgpuTextureGetHeight(texture) == 64);
    CHECK(wgpuTextureGetFormat(texture) == WGPUTextureFormat_RGBA8Unorm);
    CHECK(wgpuTextureGetUsage(texture) == WGPUTextureUsage_TextureBinding);

    WGPUTextureViewDescriptor srgb = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
    srgb.format = WGPUTextureFormat_RGBA8UnormSrgb;
    WGPUTextureView view = wgpuTextureCreateView(texture, &srgb);
    CHECK(view != NULL);
    CHECK(gpu_errors == 0);
    if (view) wgpuTextureViewRelease(view);

    wgpuTextureRelease(texture);
    CHECK(fcntl(fd, F_GETFD) != -1);
    close(fd);
}

static void rejects_size(WGPUDevice device, uint32_t width, uint32_t height) {
    int fd = -1;
    uint64_t size = 0;
    uint8_t uuid[16] = {0};
    int before = open_fds();
    CHECK(wgpuDeviceCreateExportableTexture(device, width, height, &fd, &size, uuid) == NULL);
    CHECK(fd == -1);
    CHECK(open_fds() == before);
}

static void releases_everything(WGPUDevice device) {
    int fds_before = open_fds();
    uint64_t kib_before = gpu_kib();
    if (kib_before == 0) fprintf(stderr, "skipped: driver does not report GPU memory\n");
    for (int i = 0; i < 16; i++) {
        int fd = -1;
        uint64_t size = 0;
        uint8_t uuid[16];
        WGPUTexture texture = wgpuDeviceCreateExportableTexture(device, 1920, 1080, &fd, &size, uuid);
        CHECK(texture != NULL);
        if (!texture) return;
        wgpuTextureRelease(texture);
        close(fd);
    }
    wgpuDevicePoll(device, true, NULL);
    CHECK(open_fds() == fds_before);
    // One 1080p texture is about 8 MiB; a leak would hold sixteen.
    CHECK(gpu_kib() < kib_before + 8 * 1024);
}

int main(void) {
    // Mesa's cache writer thread opens files at any moment, which would break the fd counts.
    setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
    WGPUInstance instance = wgpuCreateInstance(NULL);
    WGPUDevice vulkan = open_device(instance, WGPUBackendType_Vulkan);
    if (!vulkan) {
        fprintf(stderr, "no Vulkan device\n");
        return 1;
    }
    exports_a_shareable_texture(vulkan);
    rejects_size(vulkan, 0, 0);
    rejects_size(vulkan, 64, 0);
    rejects_size(vulkan, 1u << 20, 64);
    releases_everything(vulkan);
    wgpuDeviceRelease(vulkan);

    WGPUDevice gl = open_device(instance, WGPUBackendType_OpenGL);
    if (gl) {
        rejects_size(gl, 64, 64);
        wgpuDeviceRelease(gl);
    } else {
        fprintf(stderr, "skipped: no OpenGL adapter for the non-Vulkan case\n");
    }
    wgpuInstanceRelease(instance);
    return failures != 0;
}
