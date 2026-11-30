#!/usr/bin/env python3
# WebGPU bring-up: GetIncompleteMaterialWithFallback only null-checks, so it can
# return a material whose shader map is INCOMPLETE (failed Tint SPIR-V->WGSL).
# Rendering such a material (e.g. HUD canvas tiles in DrawDamageIndicators) does
# an out-of-bounds indirect call -> "table index is out of bounds" crash on wasm.
# Fix (PLATFORM_WASM only): walk the fallback chain to a COMPLETE material (the
# engine default), mirroring GetMaterialWithFallback, so failed materials draw as
# default instead of crashing. Relies on apply-defaultmaterial-wasm-fallback.py
# having populated GDefaultMaterials.
import io, sys
F = "/mnt/vms/ss-build/UnrealEngine/Engine/Source/Runtime/Engine/Private/Materials/MaterialRenderProxy.cpp"
s = io.open(F, encoding="utf-8").read()
MARK = "WebGPU bring-up: incomplete-material complete fallback"
if MARK in s:
    print("already patched"); sys.exit(0)
anchor = (
"\tif (!Material)\n"
"\t{\n"
"\t\tconst FMaterialRenderProxy* FallbackMaterialProxy = this;\n"
"\t\tdo\n"
"\t\t{\n"
"\t\t\tFallbackMaterialProxy = FallbackMaterialProxy->GetFallback(InFeatureLevel);\n"
"\t\t\tcheck(FallbackMaterialProxy);\n"
"\t\t\tMaterial = FallbackMaterialProxy->GetMaterialNoFallback(InFeatureLevel);\n"
"\t\t} while (!Material);\n"
"\t}"
)
if s.count(anchor) != 1:
    print("ANCHOR count=%d (expected 1)" % s.count(anchor), file=sys.stderr); sys.exit(1)
repl = (
"#if PLATFORM_WASM\n"
"\t// WebGPU bring-up: incomplete-material complete fallback. A material whose\n"
"\t// shader map failed Tint SPIR-V->WGSL is non-null but INCOMPLETE; rendering it\n"
"\t// does an out-of-bounds indirect call. Walk to a COMPLETE material (default),\n"
"\t// like GetMaterialWithFallback, so it draws as default instead of crashing.\n"
"\tif (!Material || !Material->IsRenderingThreadShaderMapComplete())\n"
"#else\n"
"\tif (!Material)\n"
"#endif\n"
"\t{\n"
"\t\tconst FMaterialRenderProxy* FallbackMaterialProxy = this;\n"
"\t\tdo\n"
"\t\t{\n"
"\t\t\tFallbackMaterialProxy = FallbackMaterialProxy->GetFallback(InFeatureLevel);\n"
"\t\t\tcheck(FallbackMaterialProxy);\n"
"\t\t\tMaterial = FallbackMaterialProxy->GetMaterialNoFallback(InFeatureLevel);\n"
"#if PLATFORM_WASM\n"
"\t\t} while (!Material || !Material->IsRenderingThreadShaderMapComplete());\n"
"#else\n"
"\t\t} while (!Material);\n"
"#endif\n"
"\t}"
)
s = s.replace(anchor, repl, 1)
io.open(F, "w", encoding="utf-8").write(s)
print("patched MaterialRenderProxy.cpp GetIncompleteMaterialWithFallback (PLATFORM_WASM)")
