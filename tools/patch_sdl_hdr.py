"""Fix SDL 3.4.16's D3D12 scRGB transition from its initial SDR swapchain."""

import sys
from pathlib import Path

root = Path(sys.argv[1])


def edit(relative, changes):
    path = root / relative
    text = path.read_text()
    if "// SGT scRGB transition" in text:
        return
    for old, new in changes:
        if text.count(old) != 1:
            raise RuntimeError(f"Unexpected SDL HDR patch anchor in {relative}")
        text = text.replace(old, new, 1)
    path.write_text("// SGT scRGB transition: local fix; original SDL license below.\n" + text)


edit(
    "src/gpu/d3d12/SDL_gpu_d3d12.c",
    [
        (
            "    // Check the color space support if necessary\n",
            """    // scRGB is the default color space for a floating-point flip swapchain.
    // Querying the current BGRA8 swapchain rejects that format transition.
    // Float display support was checked above; creation validates the new chain.
    if (swapchainComposition == SDL_GPU_SWAPCHAINCOMPOSITION_HDR_EXTENDED_LINEAR) {
        return true;
    }

    // Check the color space support if necessary
""",
        ),
        (
            """        // Support already verified if we hit this block
        IDXGISwapChain3_SetColorSpace1(
            swapchain3,
            SwapchainCompositionToColorSpace[swapchainComposition]);""",
            """        res = IDXGISwapChain3_SetColorSpace1(
            swapchain3,
            SwapchainCompositionToColorSpace[swapchainComposition]);
        if (FAILED(res)) {
            IDXGISwapChain3_Release(swapchain3);
            CHECK_D3D12_ERROR_AND_RETURN("Could not set swapchain colorspace", false);
        }""",
        ),
    ],
)
edit(
    "src/render/gpu/SDL_render_gpu.c",
    [
        (
            "        SDL_SetGPUSwapchainParameters(data->device, window, data->swapchain.composition, data->swapchain.present_mode);",
            """        if (!SDL_SetGPUSwapchainParameters(data->device, window, data->swapchain.composition, data->swapchain.present_mode)) {
            return false;
        }""",
        )
    ],
)
print("SDL D3D12 scRGB transition fix applied")
