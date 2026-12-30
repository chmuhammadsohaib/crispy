# Libraries: DLSS, FSR 3.1 and NVAPI

Three small Windows libraries in `libs/` answer what games call for upscaling and frame generation. They pass the work to
MetalFX through Crispier. None contains or loads NVIDIA or AMD code.

| Library | File | Answers |
|---|---|---|
| crispier-ngx | `nvngx.dll` | NVIDIA NGX: DLSS Super Resolution and DLSS Frame Generation, in Vulkan and Direct3D 12 |
| crispier-ffx | `amd_fidelityfx_vk.dll`, `amd_fidelityfx_dx12.dll` | AMD's FidelityFX API: FSR 3.1 upscaling and frame generation |
| NVAPI stub | `nvapi64.dll` | The NVIDIA driver version, and with `NVAPI_STUB_GPU=1` the GPU information and Reflex calls Streamline needs. Reflex itself does nothing |

`make -C libs` builds them; `build.sh libs` gives it its paths.

DLSS quality modes set the resolution a game renders at. The picture comes from MetalFX, so it differs from DLSS on an
NVIDIA GPU. Ray reconstruction and multi frame generation (3x, 4x) aren't offered.

## Signing

Games that use Streamline load an NGX runtime only if it carries a valid Windows signature. `build.sh install` makes a
certificate on your Mac (`~/Library/Crispy/signing/ngx`) and `crispy.sh` signs crispier-ngx with it. The certificate is
trusted only inside your bottles, not by macOS, and never leaves the Mac. Its authority's key is deleted right after use.

A release (Crispy.dmg) brings crispier-ngx signed already, with only its root's certificate
(`~/Library/Crispy/signing/ngx/release-ca.pem`), which `crispy.sh` trusts in each bottle in the same way. No key ships
with it ([releases](building.md#make-a-release)).

## crispier-ngx

| Variable | Default | Use |
|---|---|---|
| `KK_NGX_FG` | `1` | Offer DLSS Frame Generation. The game still decides |
| `KK_NGX_LOG` | `C:\users\Public\crispier-ngx.log` | The log |
| `KK_NGX_LOG_MAX_MB` | `4` | Its largest size; one older log is kept |
| `KK_NGX_TRACE` | `0` | `1`: log every parameter |
| `KK_NGX_UI_FROM_HUDLESS` | `0` | `1`: the game's "HUD-less" image is its interface layer (DOOM: The Dark Ages) |
| `KK_NGX_UI_MASK`, `KK_NGX_UI_UNCOMPOSITE`, `KK_NGX_UI_STILL` | `1` | With it, `0` turns off one step each: the real frame under the interface, taking the interface out of the frame, holding still what is under it |
| `KK_NGX_HUDLESS_LINEAR` | `0` | `1`: the HUD-less image is linear while the frame is sRGB |
| `KK_NGX_HDR_UI` | `1` | In HDR10, build frames from the HUD-less image and the interface image |
| `KK_NGX_HDR_UI_NITS` | `203` | The interface's brightness in that case |
| `KK_NGX_DUMP` | `0` | `<n>`: save the images of frame generation call n |
| `KK_NGX_CTL` | `C:\users\Public\crispier-ngx.ctl` | A control file, read while the game runs |

These can also change while a game runs, as `NAME=value` lines in the control file:

| Variable | Default | Use |
|---|---|---|
| `KK_NGX_FG_DT` | `raw` | The time between frames MetalFX is told: `raw`, `smooth`, `fixed:<ms>`, `0` |
| `KK_NGX_FG_JITTER` | `pass` | The jitter: as given, `0`, or `out` (in output pixels) |
| `KK_NGX_FG_REAL` | `copy` | How the real frame is written: `copy`, `driver`, `off` |
| `KK_NGX_FG_MV` | `game` | `<x>,<y>`: multiply the motion vectors |
| `KK_NGX_FG_DEPTH` | `game` | Depth direction: `game`, `auto`, `inverted`, `normal` |
| `KK_NGX_HUDLESS` | `1` | `0`: interpolate the finished frame, interface included |
| `KK_NGX_UI_IMAGE` | `0` | `1`: use the game's own interface image |
| `KK_NGX_DUMP_NOW`, `KK_NGX_DUMP_COUNT` | `0`, `3` | Save images now, and of how many calls |

## crispier-ffx

`crispy.sh fsr amd`, or `KK_AMD_FSR=1` for one run, uses the game's own AMD library instead.

| Variable | Default | Use |
|---|---|---|
| `KK_FFX_LOG` | `C:\users\Public\crispier-ffx.log` | The log |
| `KK_FFX_FG_OFF` | `0` | `1`: present without generating frames |
| `KK_FFX_D3D12_FG` | `1` | `0`: don't offer frame generation in Direct3D 12 |
| `KK_FFX_HUDLESS` | `1` | `0`: interpolate the finished frame even if the game gives one without its HUD |
| `KK_FFX_UI_COMPOSE` | `1` | Direct3D 12: `0` doesn't draw the game's interface image over the frames |
| `KK_FFX_PACING` | `0` | `1`: present from a thread and queue of its own |
| `KK_FFX_KEEP_PRESENT_MODE` | `0` | `1`: keep the game's VSync setting while frames are generated |
| `KK_FFX_JITTER_X`, `KK_FFX_JITTER_Y` | `1` | Scale of the jitter |
| `KK_FFX_PASSTHROUGH` | none | Path of an AMD library: log every call and pass it on |
| `KK_FFX_TIMING` | `0` | `1`: log slow presents |

## NVAPI stub

| Variable | Default | Use |
|---|---|---|
| `NVAPI_STUB_GPU` | `0`; `1` for Streamline games | `1`: present one NVIDIA GeForce RTX 4070 |
| `NVAPI_STUB_DRIVER_VERSION` | `58180` | The driver version: 581.80 |
| `NVAPI_STUB_LOG` | unset | Any value: log what is asked, to `C:\nvapi-stub.log` |

Without GPU mode the stub reports the driver version and nothing else, which is what games that only check it need.
