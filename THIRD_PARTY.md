# Third-party software

`build.sh` downloads these projects at the versions in `upstream/sources.txt`. This repository holds only our changes to
them, as patches and new files. Changed files keep their authors' copyright notices, and our changes are under the same
licence as the project they change.

| Project | Version | Licence | Used for |
|---|---|---|---|
| [Mesa](https://gitlab.freedesktop.org/mesa/mesa) (KosmicKrisp) | 26.3.3 | MIT | The base of Crispier |
| [Wine](https://gitlab.winehq.org/wine/wine) | 11.21 | LGPL 2.1 or later | Runs Windows programs |
| [FEX](https://github.com/FEX-Emu/FEX) | 2611.1 | MIT | Translates x86 code |
| [vkd3d-proton](https://github.com/HansKristian-Work/vkd3d-proton) with dxil-spirv | 3.1 | LGPL 2.1 or later; dxil-spirv MIT | Direct3D 12 |
| [DXVK](https://github.com/doitsujin/dxvk) | 2.7.1 | zlib | Direct3D 10 and 11, DXGI |
| [FidelityFX SDK](https://github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK) | 2.4.0 | MIT | Headers of the API crispier-ffx implements |
| [NVIDIA DLSS SDK](https://github.com/NVIDIA/DLSS) | 310.9.16 | NVIDIA RTX SDKs licence | Headers with the parameter names crispier-ngx answers to |
| [llvm-mingw](https://github.com/mstorsjo/llvm-mingw) | 20261104 | Apache 2.0 with LLVM exception, and others | Windows compiler |

## NVIDIA

The DLSS SDK is not open source and is not part of this repository. `build.sh` downloads it from NVIDIA and compiles
against its headers. By building you accept its licence, which you find in the download
(`build/src/dlss-sdk/LICENSE.txt`). No NVIDIA library is used: upscaling and frame generation are Apple's MetalFX. The
NVAPI stub is written from NVIDIA's public documentation.

## If you distribute builds

Wine and vkd3d-proton are under the LGPL: pass on their licence and the source that matches your build, which this
repository and `upstream/sources.txt` give. Mesa, FEX and DXVK ask that their notices stay with binaries. Check the NVIDIA
SDK licence before distributing crispier-ngx.

`./build.sh release` also puts in the Homebrew libraries the runtime loads: the Vulkan loader, SPIRV-Tools, FreeType,
GnuTLS, libusb and FFmpeg, with what those load. Homebrew's FFmpeg includes x264 and x265 and is under the GPL, version 3
or later, so that applies to the copy in a release. The release's `licenses` folder
(`~/Library/Crispy/licenses` once installed) has every licence, and `LIBRARIES.txt` with each version and where its
source is.

## Downloaded by the app, when you ask for it

A bottle's **Install Dependencies…** downloads Microsoft's redistributable packages, Microsoft's core fonts, Wine Mono and
Wine Gecko from their publishers. They are under their own licences and are not part of this repository.
