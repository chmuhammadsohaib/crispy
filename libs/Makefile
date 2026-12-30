# The three libraries games load for DLSS, FSR 3.1 and NVAPI, built with llvm-mingw. ../build.sh libs runs this with
# every path set; to build by hand, set MESA_SRC, NGX_SDK, FFX_SDK and LLVM_MINGW as it does.
#
#   nvngx.dll                  crispier-ngx: DLSS and DLSS frame generation through MetalFX (ARM64EC)
#   amd_fidelityfx_vk.dll      crispier-ffx: FSR 3.1 through MetalFX for Vulkan games (ARM64EC, a Wine builtin)
#   amd_fidelityfx_dx12.dll    the same for D3D12 games on vkd3d-proton
#   nvapi64.dll                the NVAPI stub (x86_64)
OUT ?= ../build/libs
SRC ?= ../build/src
MESA_SRC ?= $(SRC)/mesa
NGX_SDK ?= $(SRC)/dlss-sdk/include
FFX_SDK ?= $(SRC)/fidelityfx/Kits/FidelityFX
LLVM_MINGW ?= $(HOME)/Library/Crispy/toolchain/llvm-mingw
EC = $(LLVM_MINGW)/bin/arm64ec-w64-mingw32
X64 = $(LLVM_MINGW)/bin/x86_64-w64-mingw32
CHANNEL = $(MESA_SRC)/src/kosmickrisp/vulkan/kk_mfx_channel.h
COMMON = common/kk_vkd3d.h

WARN = -O2 -Wall -Wextra -Wno-unused-parameter -Wno-cast-function-type -Wno-unknown-warning-option
DRIVER_INC = -I$(MESA_SRC)/include -I$(MESA_SRC)/src/kosmickrisp/vulkan -Icommon
LDFLAGS = -shared -static -Wl,--no-insert-timestamp
NGX_CFLAGS = $(WARN) -std=gnu11 -DKK_NGX_D3D12 -I$(OUT)/gen -Ingx/src -I$(NGX_SDK) $(DRIVER_INC)
FFX_CFLAGS = $(WARN) -std=gnu2x -Wno-missing-field-initializers -Wno-deprecated-declarations -Wno-unknown-pragmas \
             -Iffx/src $(DRIVER_INC) -I$(FFX_SDK)/api/include -I$(FFX_SDK)/upscalers/include \
             -I$(FFX_SDK)/framegeneration/include
FFX_SOURCES = ffx/src/ffxProvider.c ffx/src/ffxFrameGeneration.c

all: $(addprefix $(OUT)/,nvngx.dll amd_fidelityfx_vk.dll amd_fidelityfx_dx12.dll nvapi64.dll)
tests: $(addprefix $(OUT)/tests/,ngxD3D12Test.exe ngxUpscaleTest.exe logCapTest.exe ffxTest.exe ffxTestD3D12.exe \
       ffxFgTestD3D12.exe kkffx_test.dll kkffx_dx12_test.dll)

# NGX parameter names, from NVIDIA's public header
$(OUT)/gen/paramNames.h: $(NGX_SDK)/nvsdk_ngx_defs.h ngx/tools/genParamNames.py
	mkdir -p $(OUT)/gen
	python3 -I ngx/tools/genParamNames.py $< $@

$(OUT)/gen/ngx-version.o: ngx/src/version.rc
	mkdir -p $(OUT)/gen
	$(EC)-windres $< -o $@

$(OUT)/gen/ffx-version.o: ffx/src/version.rc
	mkdir -p $(OUT)/gen
	$(EC)-windres $< -o $@

$(OUT)/nvngx.dll: ngx/src/ngxRuntime.c ngx/src/ngxD3D12.c $(COMMON) $(CHANNEL) $(OUT)/gen/paramNames.h $(OUT)/gen/ngx-version.o
	$(EC)-clang $(NGX_CFLAGS) $< $(OUT)/gen/ngx-version.o -o $@ $(LDFLAGS)

# Marked as Wine builtins, so a "builtin" DLL override puts them in place of a game's own copy
$(OUT)/amd_fidelityfx_vk.dll: $(FFX_SOURCES) ffx/src/kkffx.h $(CHANNEL) $(OUT)/gen/ffx-version.o
	$(EC)-clang $(FFX_CFLAGS) $(FFX_SOURCES) $(OUT)/gen/ffx-version.o -o $@ $(LDFLAGS) -lm
	python3 -I ffx/tools/markBuiltin.py $@

$(OUT)/amd_fidelityfx_dx12.dll: $(FFX_SOURCES) ffx/src/ffxSwapChainD3D12.c ffx/src/kkffx.h ffx/src/ffxUiCompositeD3D12.h $(COMMON) $(CHANNEL) $(OUT)/gen/ffx-version.o
	$(EC)-clang $(FFX_CFLAGS) -DKKFFX_DX12 $(FFX_SOURCES) ffx/src/ffxSwapChainD3D12.c $(OUT)/gen/ffx-version.o -o $@ $(LDFLAGS) -lm
	python3 -I ffx/tools/markBuiltin.py $@

$(OUT)/nvapi64.dll: nvapi/nvapi_stub.c
	mkdir -p $(OUT)
	$(X64)-clang -O2 -shared $< -o $@

# Tests: game-like x86_64 programs (docs/testing.md says how they are run). The provider under another name and
# unmarked: Wine resolves a builtin by its name, so a marked copy would load the installed one instead.
$(OUT)/tests/%.exe: ngx/tests/%.c $(OUT)/gen/paramNames.h
	mkdir -p $(OUT)/tests
	$(X64)-clang $(NGX_CFLAGS) -Wno-missing-field-initializers $< -o $@ -static -lm

$(OUT)/tests/%.exe: ffx/tests/%.c
	mkdir -p $(OUT)/tests
	$(X64)-clang $(FFX_CFLAGS) $< -o $@ -static -lm

$(OUT)/tests/kkffx_test.dll: $(OUT)/amd_fidelityfx_vk.dll
	mkdir -p $(OUT)/tests
	$(EC)-clang $(FFX_CFLAGS) $(FFX_SOURCES) $(OUT)/gen/ffx-version.o -o $@ $(LDFLAGS) -lm

$(OUT)/tests/kkffx_dx12_test.dll: $(OUT)/amd_fidelityfx_dx12.dll
	mkdir -p $(OUT)/tests
	$(EC)-clang $(FFX_CFLAGS) -DKKFFX_DX12 $(FFX_SOURCES) ffx/src/ffxSwapChainD3D12.c $(OUT)/gen/ffx-version.o -o $@ $(LDFLAGS) -lm

# The D3D12 swapchain's UI shaders, checked in as ffx/src/ffxUiCompositeD3D12.h (dxc isn't needed to build)
DXC ?= dxc
ui-shaders: ffx/src/ffxUiCompositeD3D12.hlsl ffx/tools/embedDxil.py
	mkdir -p $(OUT)/gen
	$(DXC) -T vs_6_0 -E vs -Qstrip_debug -Qstrip_reflect $< -Fo $(OUT)/gen/uiCompositeVS.dxil
	$(DXC) -T ps_6_0 -E ps -Qstrip_debug -Qstrip_reflect $< -Fo $(OUT)/gen/uiCompositePS.dxil
	python3 -I ffx/tools/embedDxil.py ffx/src/ffxUiCompositeD3D12.h uiCompositeVS=$(OUT)/gen/uiCompositeVS.dxil \
	   uiCompositePS=$(OUT)/gen/uiCompositePS.dxil

clean:
	rm -rf $(OUT)

.PHONY: all tests ui-shaders clean
