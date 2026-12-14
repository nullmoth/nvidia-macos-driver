# Local AI — Hackintosh-cuda by GeekAudio

**Hackintosh-cuda is GeekAudio's work** ([GitHub profile](https://github.com/GeekAudio),
[repository](https://github.com/GeekAudio/Hackintosh-cuda), [releases](https://github.com/GeekAudio/Hackintosh-cuda/releases)),
with contributions from manmuouo. He wrote the CUDA Driver, Runtime and cuBLAS
libraries that run over NVK, the llama.cpp CUDA build for macOS, the multi-GPU inference
package and its installer: https://github.com/GeekAudio/Hackintosh-cuda

The NullMoth driver bundles it with his permission so it installs with the driver and he
does not have to ship a separate package for NullMoth users. His licence (PolyForm
Noncommercial 1.0.0), LICENSE, NOTICE and third-party licences ship unchanged inside the
bundle. When he publishes new versions, they are merged here.

Please report problems with the bundled copy to NullMoth first; issues that are in his code
can be forwarded to [his issue tracker](https://github.com/GeekAudio/Hackintosh-cuda/issues).

## What is his and what NullMoth changed

| Part | Author |
| --- | --- |
| CUDA Driver / Runtime / cuBLAS / cuBLASLt over NVK (`cuda/`), the inference package layout, `install.sh`, `select-target.sh`, `llama-infer`, the GPU profiles and kernels | **GeekAudio** |
| `patches/0001-rtx5060-speed-and-stability.patch`: submission batching, staging buffers, VRAM placement, tiled batched GEMM, attribute and launch-limit fixes, cached graph replay, RTX 5060 shared-memory opt-in | NullMoth, on top of his code |
| `patches/0002-llama.cpp-speculative-lookup-cache.patch`: `-lcs`/`-lcd` for the speculative tool (llama.cpp, MIT) | NullMoth |
| `package/llama-infer-fast`, `package/get-models.sh`, the `NVK_CUDA_SHARED_OPTIN` line in `package/llama-infer` | NullMoth, built on his launcher |
| NVK renderer changes for CUDA (in `nvk/dlss/patch_dlss_cache.py`) | NullMoth |

## Building the bundle

1. Check out `repository` at `commit` from `UPSTREAM` and apply `patches/0001-*.patch` (`git apply`).
2. Build the `sm_120` libraries from `cuda/` on an Intel Mac:
   `make KERNEL_SM=120 OUT=build120 VULKAN_HEADERS=<Vulkan-Headers>/include build120/libcuda_nvk.dylib build120/libcudart_nvk.dylib build120/libcublas_nvk.dylib build120/libcublasLt_nvk.dylib`
   (build from a path outside a home folder; the dylibs carry source paths).
3. Build the `sm_120` llama.cpp backend with `cuda/tests/ggml-graph/build-backend.cmake` and
   `-DGGML_CUDA_FA=ON -DGGML_CUDA_GRAPHS=ON -DNVK_CUDA_GPU_ARCH=sm_120`, then set its rpath to `@loader_path`.
4. Start from his release zip `Hackintosh-cuda-v0.2.4.zip`, replace the `targets/sm_120` libraries,
   backend, renderer (the driver's NVK) and `gemm_batched_ptrarray.sm_120.cubin`; add
   `llama-speculative` and `llama-quantize` (llama.cpp b12921 + `patches/0002`) to `bin/`, and the
   files in `package/`; set `version=v3.3.0` in `VERSION`; regenerate `SYMLINKS` and `SHA256SUMS`
   the way his `cuda/inference/package-v024.sh` does.
5. `package/finish_package.sh <pkgroot> ... --ai Hackintosh-cuda-v3.3.0.zip` stages it in the driver.

Every bundle is tested on an RTX 5060 before it ships: `test-backend-ops` (all ops), Qwen3-8B
plain and speculative runs, and a real `install.sh`.

## Updating from upstream

When GeekAudio releases a new version: move `commit` and `release` in `UPSTREAM` to it, rebase
the patches (drop any he merged himself), rebuild, test as above, and credit his release in the
driver's CHANGELOG.
