#include <cuda_runtime.h>

namespace detector::detail {
namespace {

__global__ void bgr_u8_to_rgb_chw_f32_kernel(
        const unsigned char* source,
        float* destination,
        int width,
        int height) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || y >= height) return;

    const size_t pixel =
        static_cast<size_t>(y) * width + x;
    const size_t source_index = pixel * 3U;
    const size_t plane_size =
        static_cast<size_t>(width) * height;
    constexpr float kNormalize = 1.0f / 255.0f;

    destination[pixel] =
        static_cast<float>(source[source_index + 2U]) * kNormalize;
    destination[plane_size + pixel] =
        static_cast<float>(source[source_index + 1U]) * kNormalize;
    destination[plane_size * 2U + pixel] =
        static_cast<float>(source[source_index]) * kNormalize;
}

__global__ void bgra_u8_to_rgb_chw_f32_kernel(
        const unsigned char* source,
        float* destination,
        int width,
        int height) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= width || y >= height) return;

    const size_t pixel =
        static_cast<size_t>(y) * width + x;
    const size_t source_index = pixel * 4U;
    const size_t plane_size =
        static_cast<size_t>(width) * height;
    constexpr float kNormalize = 1.0f / 255.0f;

    destination[pixel] =
        static_cast<float>(source[source_index + 2U]) * kNormalize;
    destination[plane_size + pixel] =
        static_cast<float>(source[source_index + 1U]) * kNormalize;
    destination[plane_size * 2U + pixel] =
        static_cast<float>(source[source_index]) * kNormalize;
}

} // namespace

cudaError_t launch_bgr_u8_to_rgb_chw_f32(
        const unsigned char* source,
        float* destination,
        int width,
        int height,
        cudaStream_t stream) noexcept {
    constexpr dim3 block(16, 16);
    const dim3 grid(
        (width + block.x - 1) / block.x,
        (height + block.y - 1) / block.y);
    bgr_u8_to_rgb_chw_f32_kernel<<<grid, block, 0, stream>>>(
        source, destination, width, height);
    return cudaPeekAtLastError();
}

cudaError_t launch_bgra_u8_to_rgb_chw_f32(
        const unsigned char* source,
        float* destination,
        int width,
        int height,
        cudaStream_t stream) noexcept {
    constexpr dim3 block(16, 16);
    const dim3 grid(
        (width + block.x - 1) / block.x,
        (height + block.y - 1) / block.y);
    bgra_u8_to_rgb_chw_f32_kernel<<<grid, block, 0, stream>>>(
        source, destination, width, height);
    return cudaPeekAtLastError();
}

} // namespace detector::detail
