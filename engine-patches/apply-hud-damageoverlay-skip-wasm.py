#!/usr/bin/env python3
# WebGPU bring-up: the full-screen damage-overlay (DamageScreenMID / HitScreenEffect)
# is drawn via DrawMaterial as a canvas MATERIAL tile when you take damage. On wasm
# the canvas material path crashes ("table index out of bounds" in DrawTileMesh ->
# UpdateUniformExpressionCacheIfNeeded) because the material WGSL shader for the
# running shader platform (SP_WEBGPU_SM5) was not produced by the ES3_1 cook. Skip
# the cosmetic red damage flash on wasm so combat does not crash.
import io, sys
F = "/mnt/vms/ss-build/UnrealEngine/UnrealTournament/Source/UnrealTournament/Private/UTHUD.cpp"
s = io.open(F, encoding="utf-8").read()
MARK = "WebGPU bring-up: skip damage-overlay material tile"
if MARK in s:
    print("already patched"); sys.exit(0)
anchor = "\t\t\t\tDrawMaterial(DamageScreenMID, 0.0f, 0.0f, Canvas->ClipX, Canvas->ClipY, 0.0f, 0.0f, 1.0f, 1.0f);"
if s.count(anchor) != 1:
    print("ANCHOR count=%d (expected 1)" % s.count(anchor), file=sys.stderr); sys.exit(1)
repl = (
"#if !PLATFORM_WASM\n"
+ anchor + "\n"
"#else\n"
"\t\t\t\t// WebGPU bring-up: skip damage-overlay material tile. The canvas MATERIAL\n"
"\t\t\t\t// path crashes on wasm (missing WGSL shader for SP_WEBGPU_SM5 vs ES3_1 cook).\n"
"\t\t\t\t// Drop the cosmetic red damage flash so combat does not crash.\n"
"#endif"
)
s = s.replace(anchor, repl, 1)
io.open(F, "w", encoding="utf-8").write(s)
print("patched UTHUD.cpp damage-overlay DrawMaterial (skip on wasm)")
