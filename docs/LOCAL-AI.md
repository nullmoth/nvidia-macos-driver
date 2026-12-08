# Local AI — Hackintosh-cuda by GeekAudio

Local AI runs GGUF language models locally with `llama.cpp` on your NVIDIA GPU
through CUDA over NVK.

**Hackintosh-cuda is GeekAudio's work** ([GitHub profile](https://github.com/GeekAudio),
[repository](https://github.com/GeekAudio/Hackintosh-cuda),
[releases](https://github.com/GeekAudio/Hackintosh-cuda/releases)), with
contributions from **manmuouo**. It is licensed under **PolyForm Noncommercial
1.0.0**; each downloaded release archive carries its own `LICENSE`, `NOTICE` and
third-party licences (including `llama.cpp`, MIT).

Thanks also to [upstream NullMoth](https://github.com/nullmoth/nvidia-macos-driver)
for the 3.3 CUDA-over-NVK renderer fixes (modules with more than 4,096 ELF
sections, 64 KiB-plus shared-memory launches, static kernels and GPU-side kernel
chaining), which ship in this driver's NVK.

## How this driver installs it

This driver package does **not** bundle or pin Hackintosh-cuda. Instead, opting
in during driver installation stages `/Library/NullMoth/ai/ai_install.sh` and
writes `/Library/NullMoth/ai/enabled`.

When you run the helper as your normal user account **after restarting onto the
new driver**, it:

1. Queries GeekAudio's GitHub releases (`releases/latest`, or `releases/tags/<tag>`
   when `--version` is passed).
2. Verifies the release tag, asset name, allowed GitHub download URL prefix and
   GitHub's published SHA-256 digest before unpacking.
3. Checks zip integrity and verifies that every archive entry stays inside
   `Hackintosh-cuda-vX.Y.Z/` with no absolute paths or `..` traversal.
4. Runs GeekAudio's own `install.sh`, which validates the package, tests the GPU
   and installs into `~/Library/Application Support/GeekAudio/Hackintosh-cuda-Inference`.

## Enable or remove the staged helper

The driver installer prompt defaults to **No**. Existing opt-ins (recorded at
`/Library/NullMoth/ai/enabled`) are kept automatically on driver updates without
asking again.

```sh
sudo ./install.sh --local-ai=yes
```

`NULLMOTH_AI=1` is also accepted. To remove the staged helper during an update
or install, pass `--local-ai=no` (or `NULLMOTH_AI=0`). Running `uninstall.sh`
also removes `/Library/NullMoth/ai`.

Removing the staged helper or uninstalling the driver leaves GeekAudio's
per-user installation untouched; see [Remove Local AI](#remove-local-ai).

## Install, check and roll back after restarting

Run these commands as your normal user account (not with `sudo`) after
restarting onto the installed driver:

```sh
/Library/NullMoth/ai/ai_install.sh
```

Pin a specific release tag:

```sh
/Library/NullMoth/ai/ai_install.sh --version v0.2.8
```

Recheck the active installation or roll back to a previously installed version.
These run the installed copy of GeekAudio's installer and download nothing:

```sh
/Library/NullMoth/ai/ai_install.sh --check
/Library/NullMoth/ai/ai_install.sh --rollback v0.2.7
```

## Download models and run inference

From the installed `current` directory, download the default Qwen3-8B model and
DSpark drafter, then run `llama-infer-fast`:

```sh
cd "$HOME/Library/Application Support/GeekAudio/Hackintosh-cuda-Inference/current"
models="$HOME/Models/Qwen3-8B"
bash ./get-models.sh "$models"
./llama-infer-fast -m "$models/Qwen3-8B-Q4_K_M.gguf" \
    -md "$models/Qwen3-8B-DSpark-Q4_0.gguf" \
    -p 'Explain how a CPU cache works.' -n 128
```

To fetch another public GGUF from Hugging Face with its LFS checksum:

```sh
bash ./get-models.sh --hf OWNER/REPO FILE.gguf "$HOME/Models"
```

## If it does not work

The helper does not check your GPU or driver version first. It downloads the
release (about 300 MB) and GeekAudio's installer then tests CUDA on your GPU. If
that test fails, the new version is not activated and the helper prints the
removal steps below. Report what the installer printed using
[Reporting issues](#reporting-issues).

## Remove Local AI

Remove GeekAudio's installation from your account:

```sh
rm -rf "$HOME/Library/Application Support/GeekAudio/Hackintosh-cuda-Inference"
```

Downloaded models stay where you saved them. If you used the example above,
remove them with:

```sh
rm -rf "$HOME/Models/Qwen3-8B"
```

Remove the driver's helper (the driver uninstaller also does this):

```sh
sudo /Library/NullMoth/ai/ai_install.sh --remove
```

## Supported GPUs

Hackintosh-cuda currently supports Ampere, Ada and Blackwell (RTX 30, 40 and 50
series). Turing (RTX 20 and GTX 16 series) is not supported yet: the installer
reports "No compatible CUDA target with a working NVK renderer was found" and
activates nothing.

See GeekAudio's [GPU and workload compatibility list](https://github.com/GeekAudio/Hackintosh-cuda/blob/main/cuda/INFERENCE-COMPATIBILITY.md)
for tested cards, profiles and inference notes.

## Reporting issues

- Issues with Hackintosh-cuda, its installer, model scripts or inference
  behavior: report to [GeekAudio's issue tracker](https://github.com/GeekAudio/Hackintosh-cuda/issues).
- Issues with this driver, the `/Library/NullMoth/ai/ai_install.sh` helper or
  the driver's NVK renderer: report to [this fork's issue tracker](https://github.com/HighDelay/nvidia-macos-driver-nvk/issues).
