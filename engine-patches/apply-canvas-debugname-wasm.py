#!/usr/bin/env python3
# WebGPU bring-up: canvas tile/triangle RDG event-scope NAME calls
# GetIncompleteMaterialWithFallback(GMaxRHIFeatureLevel) just to label a GPU debug
# marker. RHI runs SP_WEBGPU_SM5 but materials are cooked ES3_1, so the SM5 material
# resource is absent and this cosmetic lookup crashes at shader bind ("table index
# out of bounds") during AUTHUD::DrawHUD. The real draw (DrawTileMesh) uses the
# View feature level (ES3_1) and is fine. On wasm, use a static marker name.
import io, sys
EDITS = [
 ("/mnt/vms/ss-build/UnrealEngine/Engine/Source/Runtime/Engine/Private/TileRendering.cpp",
  "CanvasDrawTiles", "CanvasTile"),
 ("/mnt/vms/ss-build/UnrealEngine/Engine/Source/Runtime/Engine/Private/TriangleRendering.cpp",
  "CanvasDrawTriangles", "CanvasTri"),
]
MARK = "WebGPU bring-up: static canvas marker name"
for F, stat, name in EDITS:
    s = io.open(F, encoding="utf-8").read()
    if MARK in s:
        print("already patched", F); continue
    anchor = ("\tRDG_EVENT_SCOPE_STAT(RenderContext.GraphBuilder, %s, \"%%s\", "
              "*MaterialRenderProxy->GetIncompleteMaterialWithFallback(GMaxRHIFeatureLevel).GetFriendlyName());" % stat)
    if s.count(anchor) != 1:
        print("ANCHOR count=%d (expected 1) in %s" % (s.count(anchor), F), file=sys.stderr); sys.exit(1)
    repl = (
      "#if PLATFORM_WASM\n"
      "\t// WebGPU bring-up: static canvas marker name. GMaxRHIFeatureLevel is SP_WEBGPU_SM5\n"
      "\t// but materials are cooked ES3_1; the SM5 lookup here crashes at shader bind. The\n"
      "\t// real DrawTileMesh uses the View feature level. Use a static GPU-marker name.\n"
      "\tRDG_EVENT_SCOPE_STAT(RenderContext.GraphBuilder, %s, \"%%s\", TEXT(\"%s\"));\n"
      "#else\n"
      "%s\n"
      "#endif" % (stat, name, anchor)
    )
    s = s.replace(anchor, repl, 1)
    io.open(F, "w", encoding="utf-8").write(s)
    print("patched", F)
print("DONE")
