// Isolated regression repro for the two Tint SPIR-V-reader blockers fixed in
// dawn_tint_bridge.cpp (2026-08-15):
//   1. switch fallthrough (parser.cc:3324 ICE)  -- DXC grouped HLSL case labels
//      (`case 1: case 2: body`) emit an empty case block that branches into the
//      next case block; killed every lit ES3.1 mobile base-pass PS via
//      ShadingModels.ush IntegrateBxDF().
//   2. OpIsInf/OpIsNan (parser.cc:2331 TINT_UNIMPLEMENTED 157/156).
//
// Assembles a minimal fragment shader containing BOTH patterns, then runs it
// through Dawn_LegalizeAndCookSpirvToWgsl() from a dlopen'd bridge .so.
//   - old (pre-fix) .so: crash-guard reports "INTERNAL COMPILER CRASH (signal 4)"
//   - fixed .so: Success=1 and the WGSL is printed (switch collapses to
//     `case 1u, 2u:`; isinf/isnan become x!=x comparisons).
//
// Build (same toolchain/includes as build_dawn_tint_bridge_so.sh):
//   see build_test_bridge_repro.sh next to this file.
// Usage: test_bridge_repro <path-to-libDawnTintBridge.so>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <dlfcn.h>

#include "spirv-tools/libspirv.hpp"
#include "dawn_tint_bridge.h"

static const char* kAsm = R"(
               OpCapability Shader
          %1 = OpExtInstImport "GLSL.std.450"
               OpMemoryModel Logical GLSL450
               OpEntryPoint Fragment %main "main" %in_var %out_var
               OpExecutionMode %main OriginUpperLeft
               OpDecorate %in_var Location 0
               OpDecorate %out_var Location 0
       %void = OpTypeVoid
       %bool = OpTypeBool
        %f32 = OpTypeFloat 32
        %u32 = OpTypeInt 32 0
         %v4 = OpTypeVector %f32 4
     %ptr_in = OpTypePointer Input %v4
    %ptr_out = OpTypePointer Output %v4
     %in_var = OpVariable %ptr_in Input
    %out_var = OpVariable %ptr_out Output
         %fn = OpTypeFunction %void
         %c0 = OpConstant %f32 0
         %c1 = OpConstant %f32 1
       %main = OpFunction %void None %fn
      %entry = OpLabel
        %inv = OpLoad %v4 %in_var
          %x = OpCompositeExtract %f32 %inv 0
      %isinf = OpIsInf %bool %x
      %isnan = OpIsNan %bool %x
       %sel1 = OpSelect %f32 %isinf %c0 %x
       %sel2 = OpSelect %f32 %isnan %c0 %sel1
         %xi = OpConvertFToU %u32 %x
               OpSelectionMerge %merge None
               OpSwitch %xi %default 1 %case1 2 %case2
    %default = OpLabel
               OpBranch %merge
      %case1 = OpLabel
               OpBranch %case2
      %case2 = OpLabel
          %y = OpFMul %f32 %sel2 %sel2
               OpBranch %merge
      %merge = OpLabel
        %phi = OpPhi %f32 %c0 %default %y %case2
          %v = OpCompositeConstruct %v4 %phi %phi %phi %phi
               OpStore %out_var %v
               OpReturn
               OpFunctionEnd
)";

int main(int argc, char** argv)
{
	if (argc < 2) { std::fprintf(stderr, "usage: %s <libDawnTintBridge.so>\n", argv[0]); return 2; }

	spvtools::SpirvTools Tools(SPV_ENV_VULKAN_1_1);
	Tools.SetMessageConsumer([](spv_message_level_t, const char*, const spv_position_t& P, const char* M)
	{
		std::fprintf(stderr, "[spvasm %zu:%zu] %s\n", P.line, P.column, M);
	});
	std::vector<uint32_t> Spirv;
	if (!Tools.Assemble(kAsm, &Spirv)) { std::fprintf(stderr, "FAIL: assembly failed\n"); return 1; }
	std::fprintf(stderr, "assembled %zu words\n", Spirv.size());

	void* H = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
	if (!H) { std::fprintf(stderr, "FAIL: dlopen: %s\n", dlerror()); return 1; }
	typedef FDawnTintCookResult (*CookFn)(const unsigned int*, unsigned int);
	typedef void (*FreeFn)(FDawnTintCookResult*);
	CookFn Cook = reinterpret_cast<CookFn>(dlsym(H, "Dawn_LegalizeAndCookSpirvToWgsl"));
	FreeFn Free = reinterpret_cast<FreeFn>(dlsym(H, "Dawn_FreeTintCookResult"));
	if (!Cook || !Free) { std::fprintf(stderr, "FAIL: dlsym: %s\n", dlerror()); return 1; }

	FDawnTintCookResult R = Cook(Spirv.data(), static_cast<unsigned int>(Spirv.size()));
	std::printf("Success=%d\n", R.Success);
	if (R.Diagnostic) std::printf("Diagnostic:\n%.*s\n", (int)R.DiagnosticLen, R.Diagnostic);
	if (R.Success && R.Wgsl) std::printf("---- WGSL ----\n%.*s\n", (int)R.WgslLen, R.Wgsl);
	const int Rc = R.Success ? 0 : 1;
	Free(&R);
	return Rc;
}
