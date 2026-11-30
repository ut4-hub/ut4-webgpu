#!/usr/bin/env python3
# WebGPU bring-up: FRendererModule::DrawTileMesh renders canvas MATERIAL tiles
# (FCanvasTileRendererItem). On wasm this path crashes ("table index out of bounds"
# in UpdateUniformExpressionCacheIfNeeded and friends) because the material WGSL
# shaders for the running shader platform (SP_WEBGPU_SM5) were not produced by the
# ES3_1 cook / were dropped by Tint. Texture + text canvas elements use the simple-
# element path (not DrawTileMesh) and are unaffected, as is world rendering. Skip
# material canvas tiles on wasm so the HUD/combat does not crash. (Revisit once the
# Tint SPIR-V->WGSL failures are fixed so these materials actually have shaders.)
import io, sys
F = "/mnt/vms/ss-build/UnrealEngine/Engine/Source/Runtime/Renderer/Private/Renderer.cpp"
s = io.open(F, encoding="utf-8").read()
MARK = "WebGPU bring-up: skip canvas material tiles"
if MARK in s:
    print("already patched"); sys.exit(0)
anchor = ("void FRendererModule::DrawTileMesh(FCanvasRenderContext& RenderContext, "
          "FMeshPassProcessorRenderState& DrawRenderState, const FSceneView& SceneView, "
          "FMeshBatch& Mesh, bool bIsHitTesting, const FHitProxyId& HitProxyId, bool bUse128bitRT)\n{")
if s.count(anchor) != 1:
    print("ANCHOR count=%d (expected 1)" % s.count(anchor), file=sys.stderr); sys.exit(1)
add = (
"\n#if PLATFORM_WASM\n"
"\t// WebGPU bring-up: skip canvas material tiles. This path crashes on wasm because\n"
"\t// the material WGSL shaders (SP_WEBGPU_SM5) were not produced by the ES3_1 cook /\n"
"\t// dropped by Tint. Texture + text canvas use the simple-element path and are fine.\n"
"\treturn;\n"
"#endif"
)
s = s.replace(anchor, anchor + add, 1)
io.open(F, "w", encoding="utf-8").write(s)
print("patched Renderer.cpp DrawTileMesh (skip canvas material tiles on wasm)")
