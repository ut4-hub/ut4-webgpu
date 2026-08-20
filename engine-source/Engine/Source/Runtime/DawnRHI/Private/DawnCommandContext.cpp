#include "DawnCommandContext.h"
#include "DawnDynamicRHI.h"
#include "DawnResources.h"
#include <stdio.h> // BINDFIX diagnostics (printf survives log stripping; UE_LOG does not)
extern void DawnLiveHandleAdd(void* H);   // LIVEHANDLE registry (DawnDynamicRHI.cpp)
extern bool DawnLiveHandleCheck(void* H);

// Verbose investigation diagnostics (the black-world/speck hunt, 2026-08).
// Default OFF: wasm console logging is expensive (printf -> JS console) and
// some probes do per-draw work. Flip to 1 to re-arm every probe; all the
// diagnostic code is kept compiled-out/dead-code-eliminated, not deleted.
#ifndef DAWNRHI_VERBOSE_DIAG
#define DAWNRHI_VERBOSE_DIAG 0
#endif

// FRAMESUM (invisible-world hunt): per-frame render-pass/draw accounting,
// always on, printed every 300th frame from RHIEndFrame. Answers definitively
// which targets the world draws land on: bb = presentable (swapchain),
// int = intermediate (SceneColor etc.). Single-threaded RHI -> plain globals.
uint32 GDawnFramePassesBB = 0, GDawnFramePassesInt = 0, GDawnFramePassesDepthOnly = 0;
uint32 GDawnFrameDrawsBB = 0, GDawnFrameDrawsInt = 0, GDawnFrameSkips = 0;
// OVERWRITE hunt: how many bb passes CLEAR, and does any bb CLEAR arrive
// AFTER the frame already drew on the backbuffer (i.e. something wipes the
// rendered scene before the HUD draws)?
uint32 GDawnFrameBBClears = 0, GDawnFrameBBClearAfterDraw = 0;
void DawnDiagFrameSummaryTick()
{
	static uint32 _fr = 0; ++_fr;
	if (_fr <= 8 || (_fr % 300) == 0)
	{
		printf("DAWNBG FRAMESUM f=%u passes(bb=%u int=%u depthOnly=%u) draws(bb=%u int=%u) skips=%u bbClears=%u bbClearAfterDraw=%u\n",
			_fr, GDawnFramePassesBB, GDawnFramePassesInt, GDawnFramePassesDepthOnly, GDawnFrameDrawsBB, GDawnFrameDrawsInt, GDawnFrameSkips, GDawnFrameBBClears, GDawnFrameBBClearAfterDraw);
		fflush(stdout);
	}
	GDawnFramePassesBB = GDawnFramePassesInt = GDawnFramePassesDepthOnly = 0;
	GDawnFrameDrawsBB = GDawnFrameDrawsInt = GDawnFrameSkips = 0;
	GDawnFrameBBClears = GDawnFrameBBClearAfterDraw = 0;
}

FDawnCommandContext::FDawnCommandContext(FDawnDynamicRHI* InOwner)
	: Owner(InOwner)
{
}

FDawnCommandContext::~FDawnCommandContext()
{
	if (ActiveRenderPass) { wgpuRenderPassEncoderRelease(ActiveRenderPass); }
	if (CommandEncoder) { wgpuCommandEncoderRelease(CommandEncoder); }
}

void FDawnCommandContext::EnsureCommandEncoder()
{
	if (!CommandEncoder)
	{
		WGPUCommandEncoderDescriptor Desc = {};
		CommandEncoder = wgpuDeviceCreateCommandEncoder(Owner->GetDevice(), &Desc);
	}
}

// ============================================================================
// REAL: minimum draw path (set pipeline, set vertex buffer, viewport, draw)
// ============================================================================

// PRIMTYPE fix: vertices (== indices) consumed by NumPrimitives of the PSO's
// primitive type. The old hardcoded NumPrimitives*3 broke every non-triangle-
// list draw: a 4-line PT_LineList batched-elements draw (8 verts, exactly-
// sized 512-byte buffer) asked Dawn for 12 vertices -> validation error ->
// the WHOLE frame's command buffer invalid -> presentedFrame=-1 freeze.
// Mirrors RHIUtilities.h GetVertexCountForPrimitiveCount for the types this
// RHI's pipelines can express.
static uint32 DawnVertexCountForPrimitives(uint32 PrimitiveType, uint32 NumPrimitives)
{
	switch (PrimitiveType)
	{
	case PT_TriangleStrip: return NumPrimitives ? NumPrimitives + 2 : 0;
	case PT_LineList:      return NumPrimitives * 2;
	case PT_PointList:     return NumPrimitives;
	case PT_TriangleList:
	default:               return NumPrimitives * 3;
	}
}

void FDawnCommandContext::RHISetStreamSource(uint32 StreamIndex, FRHIBuffer* VertexBuffer, uint32 Offset)
{
	// Multi-stream vertex input (black-world fix): store each stream's buffer
	// in its own slot; the draw path binds every slot the current PSO's
	// vertex-buffer layouts declare (slot index == StreamIndex). See
	// RHICreateGraphicsPipelineState's per-stream WGPUVertexBufferLayout
	// build — the old single "last set wins as slot 0" member made mesh
	// positions read from the tangent/UV stream -> off-screen geometry.
	if (DAWNRHI_VERBOSE_DIAG)
	{
		static uint32 _tot=0, _nz=0; ++_tot; if (StreamIndex != 0 && VertexBuffer) { ++_nz; }
		if (_nz && (_nz<=12 || (_nz%2000)==0)) { UE_LOG(LogDawnRHI, Warning, TEXT("VTXSTREAM nonzero-stream set: idx=%u buf=%p off=%u (nonzero=%u of %u total)"), StreamIndex, (void*)VertexBuffer, Offset, _nz, _tot); }
	}
	if (StreamIndex < MaxVertexStreams)
	{
		BoundVertexBuffers[StreamIndex] = static_cast<FDawnBuffer*>(VertexBuffer);
		BoundVertexBufferOffsets[StreamIndex] = Offset;
	}
}

// VTXPADFIX: shared zero-filled VERTEX buffer backing the pipeline's stride-0
// dummy attribute stream (FDawnGraphicsPipelineState::DummyVertexStreamSlot).
// With arrayStride 0 Dawn only requires offset + formatSize (<= 16 bytes for
// float32x4) to fit inside the bound buffer, so 64 bytes covers every padded
// attribute; every vertex reads zeros.
static WGPUBuffer GetDawnDummyVertexBuffer(WGPUDevice Device, WGPUQueue Queue)
{
	static WGPUBuffer Buffer = nullptr;
	if (!Buffer)
	{
		WGPUBufferDescriptor BD = {};
		BD.usage = WGPUBufferUsage_Vertex | WGPUBufferUsage_CopyDst;
		BD.size = 64;
		Buffer = wgpuDeviceCreateBuffer(Device, &BD);
		if (Buffer)
		{
			uint8 Zeros[64] = {};
			wgpuQueueWriteBuffer(Queue, Buffer, 0, Zeros, sizeof(Zeros));
		}
	}
	return Buffer;
}

// Bind every vertex-buffer slot the current PSO's layouts declare. Returns
// false (draw must be skipped) when a declared slot has no bound buffer —
// issuing the draw anyway would be a Dawn "vertex buffer not set" validation
// error that invalidates the WHOLE command buffer (see the BGSKIPDRAW
// rationale in RHIDrawPrimitive).
bool FDawnCommandContext::BindVertexStreams(uint32 FirstVertex, uint32 NumVertices, uint32 FirstInstance, uint32 NumInstances)
{
	if (!CurrentPSO) { return true; }
	const uint32 Mask = CurrentPSO->VertexStreamMask;
	for (uint32 Slot = 0; Slot < MaxVertexStreams && (Mask >> Slot) != 0; ++Slot)
	{
		if (!(Mask & (1u << Slot))) { continue; }
		// VTXPADFIX: the pipeline's stride-0 dummy attribute stream (padding
		// for shader-consumed locations the vertex declaration omitted) is
		// never fed by RHISetStreamSource — bind the shared zero buffer.
		if (CurrentPSO->DummyVertexStreamSlot == (int32)Slot)
		{
			WGPUBuffer DummyVB = GetDawnDummyVertexBuffer(Owner->GetDevice(), Owner->GetQueue());
			if (DummyVB)
			{
				wgpuRenderPassEncoderSetVertexBuffer(ActiveRenderPass, Slot, DummyVB, 0, WGPU_WHOLE_SIZE);
				continue;
			}
		}
		FDawnBuffer* Buf = BoundVertexBuffers[Slot];
		if (Buf && Buf->Buffer)
		{
			// VTXRANGE guard (defensive net under the PRIMTYPE/INSTSTEP fixes):
			// a draw whose vertex/instance range exceeds the bound buffer is a
			// Dawn validation error that invalidates the WHOLE command buffer
			// — every draw that frame discarded, presentedFrame=-1 freeze.
			// Skip just this draw instead. Lower-bounds Dawn's exact check
			// ((first+count-1)*stride + last-attribute-end) with +1 so a
			// legitimately tail-truncated buffer is never falsely skipped.
			const uint32 Stride = CurrentPSO->StreamStrides[Slot];
			const bool bInstanceStep = (CurrentPSO->InstanceStreamMask >> Slot) & 1u;
			const uint32 First = bInstanceStep ? FirstInstance : FirstVertex;
			const uint32 Count = bInstanceStep ? NumInstances : NumVertices;
			const uint32 Offset = BoundVertexBufferOffsets[Slot];
			if (Stride > 0 && Count > 0)
			{
				const uint64 Avail = (Buf->WgpuSize > Offset) ? (uint64)(Buf->WgpuSize - Offset) : 0;
				const uint64 Required = (uint64)(First + Count - 1) * Stride + 1;
				if (Required > Avail)
				{
					static uint32 _vr=0; ++_vr;
					if (_vr<=12 || (_vr%2000)==0) { UE_LOG(LogDawnRHI, Warning, TEXT("VTXRANGE: draw needs >%llu bytes at slot %u (%s stride=%u first=%u count=%u) but bound range is %llu (bufSize=%u off=%u) — draw skipped, command buffer stays valid (n=%u)"), (unsigned long long)Required, Slot, bInstanceStep ? TEXT("instance") : TEXT("vertex"), Stride, First, Count, (unsigned long long)Avail, Buf->WgpuSize, Offset, _vr); }
					return false;
				}
			}
			wgpuRenderPassEncoderSetVertexBuffer(ActiveRenderPass, Slot, Buf->Buffer, BoundVertexBufferOffsets[Slot], WGPU_WHOLE_SIZE);
		}
		else
		{
			static uint32 _vm=0; ++_vm;
			if (_vm<=12 || (_vm%2000)==0) { UE_LOG(LogDawnRHI, Warning, TEXT("VTXMISS: PSO wants vertex stream slot %u but none is bound (n=%u) — draw skipped"), Slot, _vm); }
			return false;
		}
	}
	return true;
}

void FDawnCommandContext::RHISetViewport(float MinX, float MinY, float MinZ, float MaxX, float MaxY, float MaxZ)
{
	if (ActiveRenderPass)
	{
		wgpuRenderPassEncoderSetViewport(ActiveRenderPass, MinX, MinY, MaxX - MinX, MaxY - MinY, MinZ, MaxZ);
	}
}

void FDawnCommandContext::RHISetScissorRect(bool bEnable, uint32 MinX, uint32 MinY, uint32 MaxX, uint32 MaxY)
{
	if (ActiveRenderPass)
	{
		if (bEnable)
		{
			wgpuRenderPassEncoderSetScissorRect(ActiveRenderPass, MinX, MinY, MaxX - MinX, MaxY - MinY);
		}
		else if (CurrentRTWidth > 0 && CurrentRTHeight > 0)
		{
			// Reset to the full render target -- Slate disables the scissor after
			// clipping an element; leaving a stale small scissor clips everything
			// after it to a tiny rect (the whole UI collapsed to a corner).
			wgpuRenderPassEncoderSetScissorRect(ActiveRenderPass, 0, 0, CurrentRTWidth, CurrentRTHeight);
		}
	}
}

void FDawnCommandContext::RHISetGraphicsPipelineState(FRHIGraphicsPipelineState* GraphicsState, uint32 StencilRef, bool bApplyAdditionalState)
{
	checkf(ActiveRenderPass, TEXT("DawnRHI Stage 1: RHISetGraphicsPipelineState must be called between RHIBeginRenderPass/RHIEndRenderPass"));
	FDawnGraphicsPipelineState* PSO = static_cast<FDawnGraphicsPipelineState*>(GraphicsState);
	// INERT PSO (Pipeline == nullptr: fallback material whose VS/PS never
	// cooked, or pipeline creation failed — see RHICreateGraphicsPipelineState).
	// Never hand Dawn a null pipeline handle; record the PSO as current so the
	// draw path sees the null Pipeline and skips those draws.
	if (PSO && PSO->Pipeline)
	{
		wgpuRenderPassEncoderSetPipeline(ActiveRenderPass, PSO->Pipeline);
		bStripAltPipelineBound = false; // STRIPIDX: primary (Uint16-strip) variant bound
	}
	else
	{
		static uint32 _inertSetLogs = 0;
		if (_inertSetLogs++ < 8) { UE_LOG(LogDawnRHI, Warning, TEXT("DawnRHI: inert PSO set (null Pipeline) — draws until the next real PSO are skipped")); }
	}
	CurrentPSO = PSO;
	// New shader/PSO: drop the previous draw's accumulated bind-group entries + transient UBs.
	PendingBindEntries.Reset();
	PendingUBRefs.Reset(); // UBRESTABLE
	UBDelivRing.Reset();   // UBDELIV ring (delivery hunt)
	for (WGPUBuffer UB : PendingTransientUBs) { wgpuBufferRelease(UB); }
	PendingTransientUBs.Reset();
}

// ============================================================================
// Dummy fallback resources (fallback-material visibility).
//
// ~97% of DM-Chill's base-pass materials are "fallback" materials whose
// mobile-forward HLSL translation failed -> null shader maps -> the mesh draw
// passes NULL Material/Primitive uniform buffers and material textures into
// RHISetShaderParameters (SPNULLRES skips them). Those bindings then stay
// unfilled, the @group's bind group is incomplete, FlushPendingBindGroups
// returns false, and the draw is skipped.
//
// These lazily-created, cached, SHARED dummies fill any binding neither the
// draw (PendingBindEntries) nor the static-UB name match provided, keyed off
// the SAME reflected fields (Kind/TexViewDim/TexSampleType/bComparisonSampler/
// BufBindingType) the bind-group LAYOUT entry was built from at PSO-create
// time (AppendShaderBindings in DawnDynamicRHI.cpp), so each dummy matches its
// layout entry exactly and passes WebGPU validation. The geometry then issues
// with zeroed params instead of not at all.
// Never freed: one buffer + a handful of 1x1 textures + 2 samplers for the
// process lifetime, shared by every draw that needs them.
// ============================================================================

// 65536 covers any UE uniform buffer's minBindingSize and equals the default
// maxUniformBufferBindingSize limit (binding size == limit is valid).
static const uint64 GDawnDummyBufferSize = 65536;

// One zero-filled buffer serves every missing buffer binding: it carries BOTH
// Uniform and Storage usage, so it validates against layout entries of type
// Uniform, ReadOnlyStorage and Storage alike (BufBindingType is baked into the
// LAYOUT; the bind-group entry just needs a buffer with a compatible usage).
static WGPUBuffer GetDawnDummyBuffer(WGPUDevice Device, WGPUQueue Queue)
{
	static WGPUBuffer Buffer = nullptr;
	static bool bTried = false;
	if (!bTried)
	{
		bTried = true;
		WGPUBufferDescriptor BD = {};
		BD.usage = WGPUBufferUsage_Uniform | WGPUBufferUsage_Storage | WGPUBufferUsage_CopyDst;
		BD.size = GDawnDummyBufferSize;
		Buffer = wgpuDeviceCreateBuffer(Device, &BD);
		DawnLiveHandleAdd((void*)Buffer); // LIVEHANDLE
		if (Buffer)
		{
			// WebGPU zero-initializes anyway; write zeros explicitly so the
			// contents are guaranteed regardless of implementation.
			TArray<uint8> Zeros;
			Zeros.SetNumZeroed((int32)GDawnDummyBufferSize);
			wgpuQueueWriteBuffer(Queue, Buffer, 0, Zeros.GetData(), GDawnDummyBufferSize);
		}
	}
	return Buffer;
}

// Filtering (linear) sampler for plain `sampler` bindings; comparison
// (compare=Less) sampler for `sampler_comparison` (shadow PCF) bindings — a
// filtering sampler in a Comparison layout slot is rejected, and vice versa.
static WGPUSampler GetDawnDummySampler(WGPUDevice Device, bool bComparison)
{
	static WGPUSampler Samplers[2] = { nullptr, nullptr };
	static bool bTried[2] = { false, false };
	const int32 Idx = bComparison ? 1 : 0;
	if (!bTried[Idx])
	{
		bTried[Idx] = true;
		WGPUSamplerDescriptor SD = {};
		SD.addressModeU = WGPUAddressMode_ClampToEdge;
		SD.addressModeV = WGPUAddressMode_ClampToEdge;
		SD.addressModeW = WGPUAddressMode_ClampToEdge;
		SD.magFilter = WGPUFilterMode_Linear;
		SD.minFilter = WGPUFilterMode_Linear;
		SD.mipmapFilter = WGPUMipmapFilterMode_Linear;
		SD.lodMinClamp = 0.0f;
		SD.lodMaxClamp = 32.0f;
		SD.maxAnisotropy = 1;
		if (bComparison) { SD.compare = WGPUCompareFunction_Less; }
		Samplers[Idx] = wgpuDeviceCreateSampler(Device, &SD);
		DawnLiveHandleAdd((void*)Samplers[Idx]); // LIVEHANDLE
	}
	return Samplers[Idx];
}

// 1x1 dummy texture VIEW matching the reflected view dimension + sample type
// (both must match the layout entry exactly or bind-group creation fails with
// the "binding dimension"/"sample type" validation errors). Format by sample
// type: Float/UnfilterableFloat -> RGBA8Unorm (float-filterable),
// Depth -> Depth32Float, Uint -> RGBA8Uint, Sint -> RGBA8Sint.
// Dimension: 2D/2DArray -> 1-layer 2D texture; Cube/CubeArray -> 6-layer 2D
// texture with a cube(-array) view; 3D -> 1x1x1 3D; 1D -> 1x1 1D.
// Contents are zero (WebGPU zero-init) — sampling returns 0.
static WGPUTextureView GetDawnDummyTextureView(WGPUDevice Device, WGPUTextureViewDimension Dim, WGPUTextureSampleType SampleType, WGPUQueue Queue = nullptr)
{
	static TMap<uint64, WGPUTextureView> Cache; // nullptr cached too (negative result)
	const uint64 Key = ((uint64)Dim << 32) | (uint64)SampleType;
	if (WGPUTextureView* Found = Cache.Find(Key)) { return *Found; }

	WGPUTextureFormat Format;
	switch (SampleType)
	{
	case WGPUTextureSampleType_Depth: Format = WGPUTextureFormat_Depth32Float; break;
	case WGPUTextureSampleType_Uint:  Format = WGPUTextureFormat_RGBA8Uint;    break;
	case WGPUTextureSampleType_Sint:  Format = WGPUTextureFormat_RGBA8Sint;    break;
	default:                          Format = WGPUTextureFormat_RGBA8Unorm;   break; // Float / UnfilterableFloat
	}

	uint32 Layers = 1;
	WGPUTextureDimension TexDim = WGPUTextureDimension_2D;
	switch (Dim)
	{
	case WGPUTextureViewDimension_1D:        TexDim = WGPUTextureDimension_1D; break;
	case WGPUTextureViewDimension_3D:        TexDim = WGPUTextureDimension_3D; break;
	case WGPUTextureViewDimension_Cube:
	case WGPUTextureViewDimension_CubeArray: Layers = 6; break;
	default: break; // 2D / 2DArray: single layer
	}
	// Depth formats only exist as 2D textures — a depth 1D/3D binding has no
	// valid dummy; return null so the caller's skip-on-incomplete safety net
	// skips that one draw instead of tripping validation.
	if (Format == WGPUTextureFormat_Depth32Float && TexDim != WGPUTextureDimension_2D)
	{
		Cache.Add(Key, nullptr);
		return nullptr;
	}

	WGPUTextureDescriptor TD = {};
	TD.usage = WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst;
	TD.dimension = TexDim;
	TD.size = { 1, 1, (TexDim == WGPUTextureDimension_2D) ? Layers : 1 };
	TD.format = Format;
	TD.mipLevelCount = 1;
	TD.sampleCount = 1;
	WGPUTexture Tex = wgpuDeviceCreateTexture(Device, &TD);
	WGPUTextureView View = nullptr;
	// FULLBRIGHT dummies (world-lighting experiment 2026-08-18): fill
	// float-class dummy textures with WHITE instead of leaving WebGPU's
	// zero-init. A dummy-filled LIGHTMAP then contributes ~fullbright instead
	// of multiplying the world to black (zero GI = the black world revealed
	// when FOGZERO removed the haze). Uint/Sint/Depth dummies stay zero.
	// (Cleanup 2026-08-18: white fill reverted to spec zero-init — it was a
	// lighting diagnostic; real materials/lightmaps now bind and upload.)
	if (false && Tex && Queue && Format == WGPUTextureFormat_RGBA8Unorm)
	{
		const uint32 WriteLayers = (TexDim == WGPUTextureDimension_2D) ? Layers : 1u;
		const uint8 White[4] = { 255, 255, 255, 255 };
		for (uint32 L = 0; L < WriteLayers; ++L)
		{
			WGPUTexelCopyTextureInfo DstInfo = {};
			DstInfo.texture = Tex;
			DstInfo.mipLevel = 0;
			DstInfo.origin = { 0, 0, L };
			DstInfo.aspect = WGPUTextureAspect_All;
			WGPUTexelCopyBufferLayout SrcLayout = {};
			SrcLayout.offset = 0;
			SrcLayout.bytesPerRow = 256; // min alignment; single texel row
			SrcLayout.rowsPerImage = 1;
			WGPUExtent3D WriteSize = { 1, 1, 1 };
			wgpuQueueWriteTexture(Queue, &DstInfo, White, sizeof(White), &SrcLayout, &WriteSize);
		}
	}
	if (Tex)
	{
		WGPUTextureViewDescriptor VD = {};
		VD.format = Format;
		VD.dimension = Dim;
		VD.baseMipLevel = 0;
		VD.mipLevelCount = 1;
		VD.baseArrayLayer = 0;
		VD.arrayLayerCount = (TexDim == WGPUTextureDimension_2D) ? Layers : 1;
		VD.aspect = WGPUTextureAspect_All;
		View = wgpuTextureCreateView(Tex, &VD);
		DawnLiveHandleAdd((void*)View); // LIVEHANDLE
	}
	Cache.Add(Key, View);
	return View;
}

bool FDawnCommandContext::FlushPendingBindGroups()
{
	// Inert PSOs (null Pipeline) also have no BindGroupLayouts, but check
	// Pipeline explicitly: nothing may be recorded against a PSO whose
	// pipeline was never set on the encoder.
	if (!CurrentPSO || !CurrentPSO->Pipeline || !ActiveRenderPass || CurrentPSO->BindGroupLayouts.Num() == 0) { return true; }
	bool bAllGroupsComplete = true;
	if (DAWNRHI_VERBOSE_DIAG)
	{
		static TSet<void*> _seenPSO; static uint32 _pn=0;
		if (!_seenPSO.Contains((void*)CurrentPSO) && _pn < 80)
		{
			_seenPSO.Add((void*)CurrentPSO); _pn++;
			FString VN, PN;
			if (CurrentPSO->VertexShader) for (const FDawnShaderBinding& B : CurrentPSO->VertexShader->Bindings) { VN += B.Name; VN += TEXT(","); }
			if (CurrentPSO->PixelShader)  for (const FDawnShaderBinding& B : CurrentPSO->PixelShader->Bindings)  { PN += B.Name; PN += TEXT(","); }
			UE_LOG(LogDawnRHI, Warning, TEXT("PSODRAW #%u pres=%d VS[%s] PS[%s]"), _pn, bCurRTPresentable?1:0, *VN, *PN);
		}
	}
	// Build the per-group reflected layout (binding + kind + name) from VS+PS.
	TMap<uint32, TArray<FDawnShaderBinding>> LayoutByGroup;
	auto AddLayout = [&](const TArray<FDawnShaderBinding>& Bs)
	{
		for (const FDawnShaderBinding& B : Bs)
		{
			TArray<FDawnShaderBinding>& L = LayoutByGroup.FindOrAdd(B.Group);
			bool bDup=false; for (const FDawnShaderBinding& X : L) { if (X.Binding==B.Binding) { bDup=true; break; } }
			if (!bDup) { L.Add(B); }
		}
	};
	if (CurrentPSO->VertexShader) { AddLayout(CurrentPSO->VertexShader->Bindings); }
	if (CurrentPSO->PixelShader)  { AddLayout(CurrentPSO->PixelShader->Bindings); }
	for (const TPair<uint32, TArray<FDawnShaderBinding>>& LG : LayoutByGroup)
	{
		const uint32 Group = LG.Key;
		if (Group >= (uint32)CurrentPSO->BindGroupLayouts.Num()) { continue; }
		// BGLIMIT belt-and-braces: never hand a null layout to CreateBindGroup
		// (JS-glue abort, not a validation error).
		if (!CurrentPSO->BindGroupLayouts[Group])
		{
			static uint32 _nl = 0; ++_nl;
			if (_nl <= 8 || (_nl % 2000) == 0) { printf("DAWNBG BGLIMIT-NULLLAYOUT grp=%u draw skipped (n=%u)\n", Group, _nl); fflush(stdout); }
			bAllGroupsComplete = false;
			continue;
		}
		const TMap<uint32, WGPUBindGroupEntry>* Pending = PendingBindEntries.Find(Group);
		TArray<WGPUBindGroupEntry> Entries;
		// SUSPECT-NUMBERING GUARD (the 384-vs-6752 invalid-command-buffer fix):
		// a group with any MISSING binding (one needing a dummy) belongs to a
		// fallback-material draw, and for those the per-draw UB entries'
		// binding NUMBERS (FRHIShaderParameterResource::Index) are proven
		// untrustworthy — the observed failure was the 384-byte
		// MobileDirectionalLight UB delivered at Index 0 landing in
		// @binding(0), which the WGSL names View (6752 bytes): Dawn "buffer
		// bound with size 384 ... requires at least 6752" -> the WHOLE command
		// buffer invalid -> black. In such groups the reflected WGSL NAME is
		// the authority: a uniform-buffer binding whose name matches a static
		// UB binds the STATIC UB (correct identity + exact struct size) even
		// when a pending per-draw entry sits at that slot. Groups that are
		// complete without dummies (the working materials + Slate/HUD) keep
		// the previous pending-first order untouched.
		bool bSuspectNumbering = false;
		for (const FDawnShaderBinding& B : LG.Value)
		{
			if (Pending && Pending->Find(B.Binding)) { continue; }
			bool bStaticMatch = false;
			if (B.Kind == EDawnShaderBindingKind::UniformBuffer && !B.Name.IsEmpty())
				for (const TPair<FString, FRHIUniformBuffer*>& P : StaticUBsByName)
					if (B.Name.Equals(P.Key, ESearchCase::CaseSensitive)) { bStaticMatch = true; break; }
			if (!bStaticMatch) { bSuspectNumbering = true; break; }
		}
		for (const FDawnShaderBinding& B : LG.Value)
		{
			const WGPUBindGroupEntry* PendE = Pending ? Pending->Find(B.Binding) : nullptr;
			// BINDFIX (frame-3 CreateBindGroup hang): a pending entry whose
			// resource KIND does not match the reflected layout slot (e.g. a
			// buffer or sampler landing on a TEXTURE binding via a colliding
			// binding number) fails wgpuDeviceCreateBindGroup — the pass is
			// never built, the render thread never submits, screen stays
			// black. Drop the mismatched entry here so the dummy-fill below
			// provides a layout-matching resource instead.
			if (PendE)
			{
				bool bKindOk = true;
				switch (B.Kind)
				{
				case EDawnShaderBindingKind::Texture:       bKindOk = (PendE->textureView != nullptr); break;
				case EDawnShaderBindingKind::Sampler:       bKindOk = (PendE->sampler != nullptr); break;
				case EDawnShaderBindingKind::UniformBuffer: bKindOk = (PendE->buffer != nullptr); break;
				default: break;
				}
				if (!bKindOk)
				{
					static uint32 _mm = 0;
					if (_mm++ < 40)
					{
						printf("DAWNBG KINDMISMATCH grp=%u bind=%u name=%s wantKind=%d dim=%d st=%d entry(tex=%p buf=%p smp=%p sz=%u)\n",
							Group, B.Binding, TCHAR_TO_UTF8(*B.Name), (int)B.Kind, (int)B.TexViewDim, (int)B.TexSampleType,
							(void*)PendE->textureView, (void*)PendE->buffer, (void*)PendE->sampler, (uint32)PendE->size);
						fflush(stdout);
					}
					PendE = nullptr;
				}
			}
			const bool bStaticFirst = bSuspectNumbering && (B.Kind == EDawnShaderBindingKind::UniformBuffer);
			// PRIMSRC (sliver investigation, printf edition — UE_LOG is
			// stripped): what actually fills the Primitive binding at draw
			// time? REAL per-draw UB (the folded one), STATIC name-injected,
			// or DUMMY zeros (which would collapse all geometry).
			// FOGSRC: same source-tracking for the MobileBasePass UB (carries the
			// fog inscattering params — dummy/misbound here = the blue haze).
			if (B.Kind == EDawnShaderBindingKind::UniformBuffer && B.Name == TEXT("MobileBasePass"))
			{
				bool bStaticHit = false;
				for (const TPair<FString, FRHIUniformBuffer*>& P : StaticUBsByName)
					if (B.Name.Equals(P.Key, ESearchCase::CaseSensitive)) { bStaticHit = true; break; }
				const char* Src = (PendE && !(bStaticFirst && bStaticHit)) ? "REAL" : (bStaticHit ? "STATIC" : (PendE ? "REAL" : "DUMMY"));
				static uint32 _ft = 0;
				if (++_ft <= 8 || (_ft % 2000) == 0)
				{
					printf("DAWNBG FOGSRC grp=%u bind=%u src=%s pendSize=%u pendBuf=%p\n", Group, B.Binding, Src, PendE ? (uint32)PendE->size : 0u, PendE ? (void*)PendE->buffer : nullptr);
					fflush(stdout);
				}
			}
			if (B.Kind == EDawnShaderBindingKind::UniformBuffer && B.Name == TEXT("Primitive"))
			{
				bool bStaticHit = false;
				for (const TPair<FString, FRHIUniformBuffer*>& P : StaticUBsByName)
					if (B.Name.Equals(P.Key, ESearchCase::CaseSensitive)) { bStaticHit = true; break; }
				const char* Src = (PendE && !(bStaticFirst && bStaticHit)) ? "REAL" : (bStaticHit ? "STATIC" : (PendE ? "REAL" : "DUMMY"));
				static uint32 _pt = 0, _cr = 0, _cs = 0, _cd = 0;
				if (Src[0] == 'R') { ++_cr; } else if (Src[0] == 'S') { ++_cs; } else { ++_cd; }
				++_pt;
				if (_pt <= 12 || (_pt % 2000) == 0)
				{
					printf("DAWNBG PRIMSRC grp=%u bind=%u src=%s pendSize=%u | totals real=%u static=%u dummy=%u\n",
						Group, B.Binding, Src, PendE ? (uint32)PendE->size : 0u, _cr, _cs, _cd);
					fflush(stdout);
				}
			}
			// PRIMTRACE (black-world investigation): with GPUScene disabled the
			// mobile base-pass VS reads LocalToWorld from the Primitive UNIFORM
			// BUFFER (GetPrimitiveDataFromUniformBuffer, SceneData.ush) — if
			// that binding is dummy-filled (zeros), LocalToWorld==0 collapses
			// every vertex to the origin. Classify the source of the
			// Primitive/View bindings per flush: real per-draw entry, static
			// name match, or dummy.
			if (DAWNRHI_VERBOSE_DIAG && B.Kind == EDawnShaderBindingKind::UniformBuffer && (B.Name == TEXT("Primitive") || (B.Name == TEXT("View"))))
			{
				const bool bPrim = (B.Name == TEXT("Primitive"));
				bool bStaticHit = false;
				for (const TPair<FString, FRHIUniformBuffer*>& P : StaticUBsByName)
					if (B.Name.Equals(P.Key, ESearchCase::CaseSensitive)) { bStaticHit = true; break; }
				const TCHAR* Src = (PendE && !(bStaticFirst && bStaticHit)) ? TEXT("REAL-perdraw") : (bStaticHit ? TEXT("STATIC") : (PendE ? TEXT("REAL-perdraw") : TEXT("DUMMY-ZERO")));
				static uint32 _ptPrimReal=0,_ptPrimStat=0,_ptPrimDummy=0,_ptViewReal=0,_ptViewStat=0,_ptViewDummy=0,_ptn=0;
				uint32& C = bPrim ? (FCString::Strcmp(Src,TEXT("DUMMY-ZERO"))==0 ? _ptPrimDummy : (FCString::Strcmp(Src,TEXT("STATIC"))==0 ? _ptPrimStat : _ptPrimReal))
				                  : (FCString::Strcmp(Src,TEXT("DUMMY-ZERO"))==0 ? _ptViewDummy : (FCString::Strcmp(Src,TEXT("STATIC"))==0 ? _ptViewStat : _ptViewReal));
				++C; ++_ptn;
				if (_ptn <= 24 || (_ptn % 500) == 0)
				{
					UE_LOG(LogDawnRHI, Warning, TEXT("PRIMTRACE %s grp=%u bind=%u src=%s suspect=%d | totals Prim real=%u stat=%u dummy=%u / View real=%u stat=%u dummy=%u"),
						*B.Name, Group, B.Binding, Src, bSuspectNumbering?1:0, _ptPrimReal, _ptPrimStat, _ptPrimDummy, _ptViewReal, _ptViewStat, _ptViewDummy);
				}
				// PRIMBUFS (sliver investigation): how many DISTINCT WGPUBuffer
				// handles ever occupy the Primitive binding? 1 distinct handle =
				// every draw shares one UB (identity/zeros -> everything renders
				// in local space at the world origin = the sliver); many = draws
				// carry their own per-primitive UBs and the fault is elsewhere.
				if (bPrim && PendE && PendE->buffer)
				{
					static TSet<void*> _bufs; static uint32 _pb=0;
					if (_bufs.Num() < 4096) { _bufs.Add((void*)PendE->buffer); }
					if ((++_pb % 2000) == 0 || _pb <= 3) { UE_LOG(LogDawnRHI, Warning, TEXT("PRIMBUFS distinct=%d latest=%p size=%llu (n=%u)"), _bufs.Num(), (void*)PendE->buffer, (unsigned long long)PendE->size, _pb); }
				}
			}
			if (PendE && !bStaticFirst) { Entries.Add(*PendE); continue; }
			// Static UB (View/SlateView/etc) matched by name for still-empty uniform buffers
			// (and, in suspect groups, ahead of a possibly-misnumbered pending entry).
			if (B.Kind == EDawnShaderBindingKind::UniformBuffer && StaticUBsByName.Num() > 0)
			{
				FRHIUniformBuffer* Found = nullptr;
				for (const TPair<FString, FRHIUniformBuffer*>& P : StaticUBsByName)
					if (!B.Name.IsEmpty() && B.Name.Equals(P.Key, ESearchCase::CaseSensitive)) { Found = P.Value; break; }
				if (Found) { FDawnUniformBuffer* DUB = static_cast<FDawnUniformBuffer*>(Found); if (DUB->Buffer) { WGPUBindGroupEntry E={}; E.binding=B.Binding; E.buffer=DUB->Buffer; E.size=DUB->GetLayout().ConstantBufferSize; Entries.Add(E); { static uint32 _sj=0; ++_sj; if (_sj<=16 || (_sj%4000)==0) { printf("DAWNBG STATICUB grp=%u bind=%u name=%s size=%u buf=%p\n", Group, B.Binding, TCHAR_TO_UTF8(*B.Name), (uint32)E.size, (void*)DUB->Buffer); fflush(stdout); } }{ const bool _v=B.Name.Contains(TEXT("View"))&&!B.Name.Contains(TEXT("Slate")); static uint32 _si=0; if(DAWNRHI_VERBOSE_DIAG && (_v||_si++<16)) UE_LOG(LogDawnRHI, Warning, TEXT("STATICINJECT bind=%u name=%s size=%u"), B.Binding, *B.Name, (uint32)E.size); } { static uint32 _uo=0; if(DAWNRHI_VERBOSE_DIAG && PendE && _uo++<24) UE_LOG(LogDawnRHI, Warning, TEXT("UBOVERRIDE grp=%u bind=%u name=%s: static UB (size=%u) replaces misnumbered per-draw entry (size=%u)"), Group, B.Binding, *B.Name, (uint32)E.size, (uint32)PendE->size); } continue; } }
			}
			// Suspect group, uniform binding with NO static name match: keep the
			// draw's own entry after all (Material/Primitive etc live only in the
			// per-draw set; better its real data than a zero dummy).
			if (PendE) { Entries.Add(*PendE); continue; }
			// UBRESTABLE fill (black-world + collapsed-bots ROOT-CAUSE fix):
			// this binding's resource lives in a bound uniform buffer's
			// RESOURCE TABLE (material albedo Material_Texture2D_0(+Sampler),
			// LightmapResourceCluster_LightMapTexture, MobileReflection-
			// Capture_Texture, GPUSkinVFBase_Common_BoneMatrices, ...). Match
			// the reflected WGSL name "<UBShaderName>_<Member>" against the
			// captured tables of this draw's pending UBs (then static UBs)
			// and bind the real resource — BEFORE falling to the black/zero
			// dummy that made the world black and the bots collapse.
			{
				WGPUBindGroupEntry E = {};
				E.binding = B.Binding;
				bool bResFilled = false;
				auto TryUBTable = [&](FRHIUniformBuffer* UBRHI) -> bool
				{
					if (!UBRHI) { return false; }
					FDawnUniformBuffer* DUB = static_cast<FDawnUniformBuffer*>(UBRHI);
					if (DUB->ShaderName.IsEmpty() || DUB->ResTable.Num() == 0) { return false; }
					if (!B.Name.StartsWith(DUB->ShaderName + TEXT("_"), ESearchCase::CaseSensitive)) { return false; }
					const FString Suffix = B.Name.Mid(DUB->ShaderName.Len() + 1);
					for (const FDawnUniformBuffer::FTableEntry& TE : DUB->ResTable)
					{
						if (!TE.Resource || !TE.WgslName.Equals(Suffix, ESearchCase::CaseSensitive)) { continue; }
						switch (B.Kind)
						{
						case EDawnShaderBindingKind::Texture:
						{
							FDawnTexture* Tex = nullptr;
							if (TE.MemberType == (uint8)UBMT_TEXTURE) { Tex = static_cast<FDawnTexture*>((FRHITexture*)TE.Resource.GetReference()); }
							else if (TE.MemberType == (uint8)UBMT_SRV)
							{
								FDawnShaderResourceView* SRV = static_cast<FDawnShaderResourceView*>((FRHIShaderResourceView*)TE.Resource.GetReference());
								if (SRV->TextureView) { E.textureView = SRV->TextureView; }
							}
							if (Tex && Tex->View)
							{
								// Same dimension guard as BINDFIX: a wrong-dim view
								// fails CreateBindGroup and kills the pass.
								WGPUTextureViewDimension ActualDim = WGPUTextureViewDimension_2D;
								switch (Tex->GetDesc().Dimension)
								{
								case ETextureDimension::Texture2DArray:   ActualDim = WGPUTextureViewDimension_2DArray;   break;
								case ETextureDimension::Texture3D:        ActualDim = WGPUTextureViewDimension_3D;        break;
								case ETextureDimension::TextureCube:      ActualDim = WGPUTextureViewDimension_Cube;      break;
								case ETextureDimension::TextureCubeArray: ActualDim = WGPUTextureViewDimension_CubeArray; break;
								default: break;
								}
								if (ActualDim == B.TexViewDim) { E.textureView = Tex->View; }
							}
							break;
						}
						case EDawnShaderBindingKind::Sampler:
							if (TE.MemberType == (uint8)UBMT_SAMPLER)
							{
								FDawnSamplerState* Samp = static_cast<FDawnSamplerState*>((FRHISamplerState*)TE.Resource.GetReference());
								if (Samp && Samp->Sampler && !B.bComparisonSampler) { E.sampler = Samp->Sampler; }
							}
							break;
						case EDawnShaderBindingKind::UniformBuffer:
							// var<storage> members (bone matrices) arrive as SRVs.
							if (TE.MemberType == (uint8)UBMT_SRV)
							{
								FDawnShaderResourceView* SRV = static_cast<FDawnShaderResourceView*>((FRHIShaderResourceView*)TE.Resource.GetReference());
								if (SRV->Buffer) { E.buffer = SRV->Buffer; E.size = SRV->BufferSize ? SRV->BufferSize : WGPU_WHOLE_SIZE; }
							}
							break;
						default:
							break;
						}
						break; // name matched — use this entry's outcome either way
					}
					return (E.textureView != nullptr) || (E.sampler != nullptr) || (E.buffer != nullptr);
				};
				// OWNER pairing (exact, per-draw): the resource's OWNING uniform
				// buffer is the one bound at this group's prefix-matching UB
				// binding (e.g. "Material_Texture2D_0" -> the UB pending at the
				// binding reflected as "Material"). Resolve its FDawnUniformBuffer
				// through the WGPUBuffer registry and use ITS captured table —
				// this cannot pick another material's albedo.
				{
					extern FDawnUniformBuffer* DawnUBRegistryFind(void* WgpuBuf);
					for (const FDawnShaderBinding& UBB : LG.Value)
					{
						if (UBB.Kind != EDawnShaderBindingKind::UniformBuffer || UBB.Name.IsEmpty()) { continue; }
						if (!B.Name.StartsWith(UBB.Name + TEXT("_"), ESearchCase::CaseSensitive)) { continue; }
						const WGPUBindGroupEntry* OwnerE = Pending ? Pending->Find(UBB.Binding) : nullptr;
						if (OwnerE && OwnerE->buffer)
						{
							if (FDawnUniformBuffer* OwnerUB = DawnUBRegistryFind((void*)OwnerE->buffer))
							{
								if (TryUBTable(OwnerUB)) { bResFilled = true; }
							}
						}
						break; // only one UB name can prefix this binding
					}
				}
				// Newest first: with several materials cycling on one PSO, this
				// draw's own UBs are the most recently recorded.
				if (!bResFilled)
				for (int32 UBIdx = PendingUBRefs.Num() - 1; UBIdx >= 0; --UBIdx)
				{
					if (TryUBTable(PendingUBRefs[UBIdx].GetReference())) { bResFilled = true; break; }
				}
				if (!bResFilled)
				{
					for (const TPair<FString, FRHIUniformBuffer*>& P : StaticUBsByName)
					{
						if (TryUBTable(P.Value)) { bResFilled = true; break; }
					}
				}
				// MATMISS diag: a Material_* binding about to fall to the dummy —
				// print WHY (how many candidate UBs, their shader names/table sizes).
				if (!bResFilled && B.Name.StartsWith(TEXT("Material_"), ESearchCase::CaseSensitive))
				{
					static uint32 _mm2 = 0; ++_mm2;
					if (_mm2 <= 16 || (_mm2 % 2000) == 0)
					{
						printf("DAWNBG MATMISS bind=%u name=%s pendUBs=%d:", B.Binding, TCHAR_TO_UTF8(*B.Name), PendingUBRefs.Num());
						for (int32 Mi = FMath::Max(0, PendingUBRefs.Num() - 6); Mi < PendingUBRefs.Num(); ++Mi)
						{
							FDawnUniformBuffer* MU = static_cast<FDawnUniformBuffer*>(PendingUBRefs[Mi].GetReference());
							printf(" [%s|%d]", TCHAR_TO_UTF8(*MU->ShaderName), MU->ResTable.Num());
						}
						printf(" deliv=");
						for (const FString& D : UBDelivRing) { printf("(%s)", TCHAR_TO_UTF8(*D)); }
						printf("\n");
						fflush(stdout);
					}
				}
				if (bResFilled)
				{
					static uint32 _uf = 0; ++_uf;
					if (_uf <= 24 || (_uf % 5000) == 0) { printf("DAWNBG UBRESBIND grp=%u bind=%u name=%s (n=%u)\n", Group, B.Binding, TCHAR_TO_UTF8(*B.Name), _uf); fflush(stdout); }
					Entries.Add(E);
					continue;
				}
			}
			// Step 3 (fallback-material visibility): neither the draw's own
			// parameters nor a static UB provided this binding — typically a
			// fallback material whose Material/Primitive UBs + textures came
			// in as null (SPNULLRES). Fill it with a shared dummy matching the
			// reflected layout entry so the group is COMPLETE and the draw
			// issues instead of being skipped. See the dummy providers above
			// FlushPendingBindGroups for the layout-matching rules.
			{
				WGPUBindGroupEntry E = {};
				E.binding = B.Binding;
				bool bFilled = false;
				switch (B.Kind)
				{
				case EDawnShaderBindingKind::UniformBuffer:
					// Also covers var<storage,...> bindings (recorded with
					// Kind==UniformBuffer + BufBindingType carrying the storage
					// distinction) — the dummy has Uniform|Storage usage.
					E.buffer = GetDawnDummyBuffer(Owner->GetDevice(), Owner->GetQueue());
					E.size = GDawnDummyBufferSize;
					bFilled = (E.buffer != nullptr);
					// DUMMYUB printf (black-world lighting hunt): NAME every
					// uniform/storage binding that falls to the zero dummy — a
					// PrecomputedLighting/LightmapResourceCluster name here means
					// real lightmap samples get multiplied by zero scale/bias.
					{
						static uint32 _dub = 0;
						const bool bGun = B.Name.Contains(TEXT("BoneMatrices")) || B.Name.Contains(TEXT("LightMap")) || B.Name.Contains(TEXT("Lightmap")) || B.Name.Contains(TEXT("Precomputed")) || B.Name.Contains(TEXT("SkyLight")) || B.Name.Contains(TEXT("Reflection")) || B.Name.Contains(TEXT("IndirectLighting")) || B.Name.Contains(TEXT("DirectionalLight"));
						static uint32 _gunub = 0;
						if (bFilled && (_dub++ < 60 || (bGun && (++_gunub <= 20 || (_gunub % 500) == 0)))) { printf("DAWNBG DUMMYUB grp=%u bind=%u name=%s%s\n", Group, B.Binding, TCHAR_TO_UTF8(*B.Name), bGun ? " <-GUN" : ""); fflush(stdout); }
					}
					break;
				case EDawnShaderBindingKind::Texture:
					E.textureView = GetDawnDummyTextureView(Owner->GetDevice(), B.TexViewDim, B.TexSampleType, Owner->GetQueue());
					bFilled = (E.textureView != nullptr);
					// DUMMYFILL printf (lighting hunt): NAME every texture binding
					// that ends up dummy-filled — a lightmap/skylight name here is
					// the black-world smoking gun.
					{
						static uint32 _dfp = 0;
						const bool bGunT = B.Name.Contains(TEXT("LightMap")) || B.Name.Contains(TEXT("Lightmap")) || B.Name.Contains(TEXT("SkyLight")) || B.Name.Contains(TEXT("Reflection")) || B.Name.Contains(TEXT("Material_Texture"));
						static uint32 _guntx = 0;
						if (bFilled && (_dfp++ < 60 || (bGunT && (++_guntx <= 20 || (_guntx % 500) == 0)))) { printf("DAWNBG DUMMYTEX grp=%u bind=%u dim=%d st=%d name=%s%s\n", Group, B.Binding, (int)B.TexViewDim, (int)B.TexSampleType, TCHAR_TO_UTF8(*B.Name), bGunT ? " <-GUN" : ""); fflush(stdout); }
					}
					break;
				case EDawnShaderBindingKind::Sampler:
					E.sampler = GetDawnDummySampler(Owner->GetDevice(), B.bComparisonSampler);
					bFilled = (E.sampler != nullptr);
					break;
				default:
					break; // Unknown kind: leave unfilled -> safety-net skip below
				}
				if (bFilled)
				{
					static uint32 _df = 0;
					if (DAWNRHI_VERBOSE_DIAG && _df++ < 40) { UE_LOG(LogDawnRHI, Warning, TEXT("DUMMYFILL grp=%u bind=%u kind=%d dim=%d st=%d cmp=%d name=%s"), Group, B.Binding, (int)B.Kind, (int)B.TexViewDim, (int)B.TexSampleType, B.bComparisonSampler?1:0, *B.Name); }
					Entries.Add(E);
					continue;
				}
			}
		}
		if (Entries.Num() != LG.Value.Num())
		{
			static uint32 _bi=0;
			if (_bi++ < 600)
			{
				UE_LOG(LogDawnRHI, Warning, TEXT("BGINCOMPLETE grp=%u have=%d need=%d staticUB=%d"), Group, Entries.Num(), LG.Value.Num(), StaticUBsByName.Num());
				for (const FDawnShaderBinding& B : LG.Value)
				{
					bool bHave = (Pending && Pending->Find(B.Binding));
					UE_LOG(LogDawnRHI, Warning, TEXT("   BGImiss bind=%u kind=%d name=%s filled=%d"), B.Binding, (int)B.Kind, *B.Name, bHave?1:0);
				}
			}
			bAllGroupsComplete = false;
			continue;
		}
		// NULLHANDLE validation (the getJsObject ASSERT-abort fix): every entry
		// handle must be non-null AND currently registered live — the emdawn
		// glue hard-aborts on unregistered ids (observed with materials
		// referencing the engine-rejected FastBlueNoise texture). Bad entries
		// are re-dummied by reflected kind; if that fails the draw is skipped.
		// Never hand a null/stale handle to wgpuDeviceCreateBindGroup.
		{
			bool bEntriesOk = true;
			for (WGPUBindGroupEntry& E : Entries)
			{
				void* H = E.sampler ? (void*)E.sampler : (E.textureView ? (void*)E.textureView : (void*)E.buffer);
				if (DawnLiveHandleCheck(H)) { continue; }
				const FDawnShaderBinding* RB = nullptr;
				for (const FDawnShaderBinding& Bi : LG.Value) { if (Bi.Binding == E.binding) { RB = &Bi; break; } }
				static uint32 _nh = 0; ++_nh;
				if (_nh <= 16 || (_nh % 2000) == 0) { printf("DAWNBG NULLHANDLE grp=%u bind=%u h=%p name=%s -> %s (n=%u)\n", Group, E.binding, H, RB ? TCHAR_TO_UTF8(*RB->Name) : "?", RB ? "dummy" : "skip", _nh); fflush(stdout); }
				bool bSub = false;
				if (RB)
				{
					WGPUBindGroupEntry NewE = {};
					NewE.binding = E.binding;
					switch (RB->Kind)
					{
					case EDawnShaderBindingKind::UniformBuffer:
						NewE.buffer = GetDawnDummyBuffer(Owner->GetDevice(), Owner->GetQueue());
						NewE.size = GDawnDummyBufferSize;
						bSub = (NewE.buffer != nullptr);
						break;
					case EDawnShaderBindingKind::Texture:
						NewE.textureView = GetDawnDummyTextureView(Owner->GetDevice(), RB->TexViewDim, RB->TexSampleType, Owner->GetQueue());
						bSub = (NewE.textureView != nullptr);
						break;
					case EDawnShaderBindingKind::Sampler:
						NewE.sampler = GetDawnDummySampler(Owner->GetDevice(), RB->bComparisonSampler);
						bSub = (NewE.sampler != nullptr);
						break;
					default:
						break;
					}
					if (bSub) { E = NewE; }
				}
				if (!bSub) { bEntriesOk = false; break; }
			}
			if (!bEntriesOk)
			{
				bAllGroupsComplete = false;
				continue;
			}
		}
		// BGLIMIT belt-and-braces: pre-flight the entry counts against the
		// device per-stage limits before calling CreateBindGroup — an
		// over-limit group hard-aborts inside the emdawn JS glue (the
		// 18-texture-material ~15s black-screen crash). Conservative (totals
		// vs per-stage limits): a skipped draw beats a dead game.
		{
			extern uint32 GDawnLimitMaxSamplersPerStage, GDawnLimitMaxSampledTexPerStage;
			uint32 NumSmp = 0, NumTex = 0;
			for (const WGPUBindGroupEntry& E : Entries)
			{
				if (E.sampler) { ++NumSmp; }
				else if (E.textureView) { ++NumTex; }
			}
			if (NumSmp > GDawnLimitMaxSamplersPerStage || NumTex > GDawnLimitMaxSampledTexPerStage)
			{
				static uint32 _bgo = 0; ++_bgo;
				if (_bgo <= 12 || (_bgo % 2000) == 0) { printf("DAWNBG BGLIMIT grp=%u samplers=%u tex=%u over device limits (s=%u t=%u) — draw skipped (n=%u)\n", Group, NumSmp, NumTex, GDawnLimitMaxSamplersPerStage, GDawnLimitMaxSampledTexPerStage, _bgo); fflush(stdout); }
				bAllGroupsComplete = false;
				continue;
			}
		}
		WGPUBindGroupDescriptor BgDesc = {};
		BgDesc.layout = CurrentPSO->BindGroupLayouts[Group];
		BgDesc.entryCount = Entries.Num();
		BgDesc.entries = Entries.GetData();
		WGPUBindGroup BindGroup = wgpuDeviceCreateBindGroup(Owner->GetDevice(), &BgDesc);
		if (BindGroup) { wgpuRenderPassEncoderSetBindGroup(ActiveRenderPass, Group, BindGroup, 0, nullptr); wgpuBindGroupRelease(BindGroup); }
	}
	return bAllGroupsComplete;
}

void FDawnCommandContext::RHIDrawPrimitive(uint32 BaseVertexIndex, uint32 NumPrimitives, uint32 NumInstances)
{
	checkf(ActiveRenderPass, TEXT("DawnRHI Stage 1: RHIDrawPrimitive requires an active render pass"));
	// Inert PSO (null Pipeline): no pipeline is set on the encoder — issuing a
	// draw would be a Dawn validation error. Skip the draw entirely.
	if (!CurrentPSO || !CurrentPSO->Pipeline) { static uint32 _sk=0; if(_sk++<8) UE_LOG(LogDawnRHI, Warning, TEXT("DawnRHI: skipping RHIDrawPrimitive on inert PSO")); return; }
	// Incomplete bind group (fallback material passing null Material/Primitive
	// UBs / textures — see SPNULLRES): issuing the draw anyway is a Dawn
	// validation error ("No bind group set at group index 0") that INVALIDATES
	// THE WHOLE COMMAND BUFFER — every good draw in it is discarded (black
	// screen). Skip the draw; the encoder/pass state is untouched at this
	// point (vertex buffer is only set after the flush), and the pending
	// bind-entry accumulation is left exactly as a real draw would leave it
	// (it persists across draws of the same PSO and is reset on PSO change).
	if (!FlushPendingBindGroups())
	{
		static uint32 _bgs=0; ++_bgs;
		if (_bgs<=8 || (_bgs%500)==0) { UE_LOG(LogDawnRHI, Warning, TEXT("BGSKIPDRAW: RHIDrawPrimitive skipped on incomplete bind group (n=%u) — command buffer stays valid"), _bgs); }
		return;
	}
	// PRIMTYPE fix: derive the vertex count from the PSO's primitive type (the
	// old NumPrimitives*3 over-asked line-list draws — see the helper above).
	// FRAGLESS guard: a fragment-less (depth-only) pipeline in a pass WITH a
	// color attachment is a Dawn attachment-compat error -> skip this draw.
	if (CurrentPSO->bFragmentless && bCurPassHasColor) { ++GDawnFrameSkips; static uint32 _fs=0; ++_fs; if (_fs<=8||(_fs%2000)==0){ UE_LOG(LogDawnRHI, Warning, TEXT("FRAGSKIP: depth-only PSO drawn in a color pass — draw skipped (n=%u)"), _fs); } return; }
	const uint32 VertexCount = DawnVertexCountForPrimitives(CurrentPSO->PrimitiveType, NumPrimitives);
	if (!BindVertexStreams(BaseVertexIndex, VertexCount, 0, FMath::Max<uint32>(NumInstances, 1))) { ++GDawnFrameSkips; return; }
	wgpuRenderPassEncoderDraw(ActiveRenderPass, VertexCount, NumInstances, BaseVertexIndex, 0);
	if (bCurRTPresentable && bCurPassHasColor) { ++GDawnFrameDrawsBB; } else { ++GDawnFrameDrawsInt; }
}

void FDawnCommandContext::RHIBeginRenderPass(const FRHIRenderPassInfo& InInfo, const TCHAR* InName)
{
	EnsureCommandEncoder();

	FDawnTexture* ColorTex = static_cast<FDawnTexture*>(InInfo.ColorRenderTargets[0].RenderTarget);
	if (ColorTex) { CurrentRTWidth = (uint32)ColorTex->GetDesc().Extent.X; CurrentRTHeight = (uint32)ColorTex->GetDesc().Extent.Y; }
	bCurRTPresentable = ColorTex && EnumHasAnyFlags(ColorTex->GetDesc().Flags, ETextureCreateFlags::Presentable);
	if (DAWNRHI_VERBOSE_DIAG) { static uint32 _rp=0; if((_rp++%120)==0) UE_LOG(LogTemp, Warning, TEXT("RTDIAG: render target %ux%u"), CurrentRTWidth, CurrentRTHeight); }
	if (DAWNRHI_VERBOSE_DIAG) if (ColorTex) { const bool bPresentable = EnumHasAnyFlags(ColorTex->GetDesc().Flags, ETextureCreateFlags::Presentable); static uint32 _bt=0; static uint32 _pres=0; if (bPresentable) { if(_pres++<8) UE_LOG(LogTemp, Warning, TEXT("RPTGT-BACKBUFFER %ux%u tex=%p (pass=%u)"), CurrentRTWidth, CurrentRTHeight, (void*)ColorTex->Texture, _bt); } else if ((_bt%400)==0) { UE_LOG(LogTemp, Warning, TEXT("RPTGT-intermediate %ux%u tex=%p"), CurrentRTWidth, CurrentRTHeight, (void*)ColorTex->Texture); } _bt++; }
	// wndr: allow DEPTH-ONLY render passes (custom-depth / depth pre-pass have NO color target,
	// only depth). The old checkf(ColorTex) aborted the game ("RHIBeginRenderPass requires
	// ColorRenderTargets[0]") once weapon/effect custom-depth passes started running -> ~frame-605
	// mid-match crash. A WebGPU render pass is valid with 0 color attachments as long as it has depth.
	FDawnTexture* WndrDepthProbe = static_cast<FDawnTexture*>(InInfo.DepthStencilRenderTarget.DepthStencilTarget);
	const bool bWndrHasColor = (ColorTex != nullptr && ColorTex->View != nullptr);
	checkf(bWndrHasColor || (WndrDepthProbe && WndrDepthProbe->View), TEXT("DawnRHI: RHIBeginRenderPass needs at least a color or depth target"));

	WGPURenderPassColorAttachment ColorAttach = {};
	if (bWndrHasColor)
	{
	ColorAttach.view = ColorTex->RTView ? ColorTex->RTView : ColorTex->View;
	// Honour the render pass's real load action. Slate composites the UI in MANY passes
	// (first clears, the rest LOAD to preserve prior batches); the old always-Clear
	// erased every previous pass -> only the final pass survived -> black screen.
	const ERenderTargetLoadAction ColorLoadAction = GetLoadAction(InInfo.ColorRenderTargets[0].Action);
	ColorAttach.loadOp = (ColorLoadAction == ERenderTargetLoadAction::ELoad) ? WGPULoadOp_Load : WGPULoadOp_Clear;
	ColorAttach.storeOp = WGPUStoreOp_Store;
#if PLATFORM_WASM
	{ static uint32 _lo=0; if(bCurRTPresentable) { ++_lo; if (_lo<=80 || (_lo%997)==0) UE_LOG(LogDawnRHI, Warning, TEXT("RPLOADOP bb loadOp=%s tex=%p n=%u"), ColorAttach.loadOp==WGPULoadOp_Clear?TEXT("CLEAR"):TEXT("LOAD"), (void*)ColorTex->Texture, _lo); } }
#endif
	ColorAttach.clearValue = { 0.0, 0.0, 0.0, 1.0 };
	ColorAttach.depthSlice = WGPU_DEPTH_SLICE_UNDEFINED;
	}

	WGPURenderPassDescriptor RpDesc = {};
	RpDesc.colorAttachmentCount = bWndrHasColor ? 1 : 0;
	RpDesc.colorAttachments = bWndrHasColor ? &ColorAttach : nullptr;

	WGPURenderPassDepthStencilAttachment DepthAttach = {};
	FDawnTexture* DepthTex = static_cast<FDawnTexture*>(InInfo.DepthStencilRenderTarget.DepthStencilTarget);
	if (DepthTex && DepthTex->View)
	{
		DepthAttach.view = DepthTex->RTView ? DepthTex->RTView : DepthTex->View;
		DepthAttach.depthLoadOp = WGPULoadOp_Clear;
		DepthAttach.depthStoreOp = WGPUStoreOp_Store;
		// Reversed-Z (UE default): the depth buffer must clear to the UE-requested value
		// (0.0 = far for reversed-Z), NOT a hardcoded 1.0. With 1.0 + the GreaterEqual test,
		// every scene fragment fails depth -> nothing rasterizes -> black world behind the UI.
		DepthAttach.depthClearValue = 0.0f; // reversed-Z far plane (UE default); was 1.0 -> depth-rejected all scene geometry -> black
		DepthAttach.depthReadOnly = false;
		RpDesc.depthStencilAttachment = &DepthAttach;
	}

	// FRAGLESS + FRAMESUM: remember whether this pass has a color attachment
	// and count the pass by kind.
	bCurPassHasColor = bWndrHasColor;
	if (!bWndrHasColor) { ++GDawnFramePassesDepthOnly; }
	else if (bCurRTPresentable)
	{
		++GDawnFramePassesBB;
		if (ColorAttach.loadOp == WGPULoadOp_Clear)
		{
			++GDawnFrameBBClears;
			if (GDawnFrameDrawsBB > 0) { ++GDawnFrameBBClearAfterDraw; } // something wipes an already-drawn backbuffer
		}
	}
	else { ++GDawnFramePassesInt; }

	ActiveRenderPass = wgpuCommandEncoderBeginRenderPass(CommandEncoder, &RpDesc);
}

void FDawnCommandContext::RHIEndRenderPass()
{
	checkf(ActiveRenderPass, TEXT("DawnRHI: RHIEndRenderPass without a matching RHIBeginRenderPass"));
	wgpuRenderPassEncoderEnd(ActiveRenderPass);
	wgpuRenderPassEncoderRelease(ActiveRenderPass);
	ActiveRenderPass = nullptr;
}

void FDawnCommandContext::SubmitToQueue()
{
	{ static uint32 _sq=0, _sn=0; if (CommandEncoder) { if(++_sq<=16||(_sq%300)==0){ printf("WNDR SUBMITQ n=%u ENCODER-VALID\n", _sq); fflush(stdout);} } else { if(++_sn<=16){ printf("WNDR SUBMITQ NULL-ENCODER n=%u\n", _sn); fflush(stdout);} } }
	if (CommandEncoder)
	{
		// Issue-2 visibility: prove in the console whether frame submits happen
		// at all before/around the blockSite=6 game-thread park.
		if (DAWNRHI_VERBOSE_DIAG) { static uint32 _sub=0; ++_sub; if (_sub<=8 || (_sub%300)==0) { UE_LOG(LogDawnRHI, Warning, TEXT("DAWNSUBMIT n=%u"), _sub); } }
		WGPUCommandBufferDescriptor CbDesc = {};
		WGPUCommandBuffer CmdBuf = wgpuCommandEncoderFinish(CommandEncoder, &CbDesc);
		wgpuQueueSubmit(Owner->GetQueue(), 1, &CmdBuf);
		wgpuCommandBufferRelease(CmdBuf);
		wgpuCommandEncoderRelease(CommandEncoder);
		CommandEncoder = nullptr;
	}
}

// ============================================================================
// Stub bodies (checkNoEntry) for everything a bare triangle never hits —
// compute, transitions/barriers, UAVs, breadcrumbs, indexed/indirect draws,
// depth-bounds, texture copy, legacy bound-shader-state path.
// ============================================================================

void FDawnCommandContext::RHISetComputePipelineState(FRHIComputePipelineState* ComputePipelineState)
{
	// no-op: DawnRHI runs no compute (mobile compute shaders don't cross-compile to WGSL); the pass is skipped.
}

void FDawnCommandContext::RHIDispatchComputeShader(uint32 ThreadGroupCountX, uint32 ThreadGroupCountY, uint32 ThreadGroupCountZ)
{
	// no-op: DawnRHI runs no compute; the dispatch is skipped (its output buffers keep their prior/cleared contents).
}

void FDawnCommandContext::RHIDispatchIndirectComputeShader(FRHIBuffer* ArgumentBuffer, uint32 ArgumentOffset)
{
	// no-op: DawnRHI runs no compute; indirect dispatch skipped.
}

void FDawnCommandContext::RHIBeginTransitions(TArrayView<const FRHITransition*> Transitions)
{
	// no-op (WebGPU manages barriers automatically; others are non-essential to the UI render path)
}

void FDawnCommandContext::RHIEndTransitions(TArrayView<const FRHITransition*> Transitions)
{
	// no-op (WebGPU manages barriers automatically; others are non-essential to the UI render path)
}

void FDawnCommandContext::RHIClearUAVFloat(FRHIUnorderedAccessView* UnorderedAccessViewRHI, const FVector4f& Values)
{
	// no-op (WebGPU manages barriers automatically; others are non-essential to the UI render path)
}

void FDawnCommandContext::RHIClearUAVUint(FRHIUnorderedAccessView* UnorderedAccessViewRHI, const FUintVector4& Values)
{
	// no-op (WebGPU manages barriers automatically; others are non-essential to the UI render path)
}

void FDawnCommandContext::RHISetShaderParameters(FRHIComputeShader* ComputeShader, TConstArrayView<uint8> InParametersData, TConstArrayView<FRHIShaderParameter> InParameters, TConstArrayView<FRHIShaderParameterResource> InResourceParameters, TConstArrayView<FRHIShaderParameterResource> InBindlessParameters)
{
	// no-op: DawnRHI runs no compute; compute shader parameters are ignored.
}

// Derive the shader-side uniform-buffer name from the layout debug name:
// FViewUniformShaderParameters -> View, FMobileBasePassUniformParameters ->
// MobileBasePass, FSlateViewUniformParameters -> SlateView. This is the name
// the cooked WGSL var carries (see the bridge's WNDR rename pass), so the
// draw-time static-UB match can bind it exactly.
FString DawnDeriveShaderUBName(const FString& DebugName) // UBRESTABLE: also used by DawnCaptureUBResourceTable (DawnDynamicRHI.cpp)
{
	FString N = DebugName;
	if (N.Len() > 1 && N[0] == TEXT('F') && FChar::IsUpper(N[1])) { N.RightChopInline(1); }
	static const TCHAR* const Suffixes[] = { TEXT("UniformShaderParameters"), TEXT("UniformParameters"), TEXT("ShaderParameters"), TEXT("Parameters") };
	for (const TCHAR* Sfx : Suffixes) { if (N.EndsWith(Sfx, ESearchCase::CaseSensitive)) { N.LeftChopInline(FCString::Strlen(Sfx)); break; } }
	return N;
}

void FDawnCommandContext::RHISetStaticUniformBuffers(const FUniformBufferStaticBindings& InUniformBuffers)
{
	for (int32 i = 0; i < InUniformBuffers.GetUniformBufferCount(); ++i)
	{
		if (FRHIUniformBuffer* UB = InUniformBuffers.GetUniformBuffer(i))
		{
			StaticUBsByName.Add(UB->GetLayout().GetDebugName(), UB);
			{ const FString DKey = DawnDeriveShaderUBName(UB->GetLayout().GetDebugName()); if (!DKey.IsEmpty()) StaticUBsByName.Add(DKey, UB); }
			if (DAWNRHI_VERBOSE_DIAG) { const FString _n=UB->GetLayout().GetDebugName(); const bool _v=_n.Contains(TEXT("View"))&&!_n.Contains(TEXT("Slate")); static uint32 _su=0; if(_v||_su++<8) UE_LOG(LogTemp, Warning, TEXT("STATICUB set name=%s size=%u"), *_n, UB->GetLayout().ConstantBufferSize); }
		}
	}
}

void FDawnCommandContext::RHISetStaticUniformBuffer(FUniformBufferStaticSlot Slot, FRHIUniformBuffer* UniformBuffer)
{
	if (UniformBuffer)
	{
		StaticUBsByName.Add(UniformBuffer->GetLayout().GetDebugName(), UniformBuffer);
		{ const FString DKey = DawnDeriveShaderUBName(UniformBuffer->GetLayout().GetDebugName()); if (!DKey.IsEmpty()) StaticUBsByName.Add(DKey, UniformBuffer); }
	}
}

#if WITH_RHI_BREADCRUMBS
void FDawnCommandContext::RHIBeginBreadcrumbGPU(FRHIBreadcrumbNode* Breadcrumb)
{
	// no-op (WebGPU manages barriers automatically; others are non-essential to the UI render path)
}

void FDawnCommandContext::RHIEndBreadcrumbGPU(FRHIBreadcrumbNode* Breadcrumb)
{
	// no-op (WebGPU manages barriers automatically; others are non-essential to the UI render path)
}
#endif

void FDawnCommandContext::RHISetMultipleViewports(uint32 Count, const FViewportBounds* Data)
{
	checkNoEntry();
}

void FDawnCommandContext::RHIBeginRenderQuery(FRHIRenderQuery* RenderQuery)
{
	// no-op: render queries are inert on this backend (results read as
	// "available, visible" — see RHIGetRenderQueryResult); occlusion caps are
	// cleared in Init(), this just keeps cap-ignoring paths from aborting.
}

void FDawnCommandContext::RHIEndRenderQuery(FRHIRenderQuery* RenderQuery)
{
	// no-op: see RHIBeginRenderQuery.
}

void FDawnCommandContext::RHISetShaderParameters(FRHIGraphicsShader* Shader, TConstArrayView<uint8> InParametersData, TConstArrayView<FRHIShaderParameter> InParameters, TConstArrayView<FRHIShaderParameterResource> InResourceParameters, TConstArrayView<FRHIShaderParameterResource> InBindlessParameters)
{
	// Stage 2 fallback / multi-@group fix (this session): when the bound PSO
	// carries real reflection data (FDawnVertexShader/FDawnPixelShader::
	// Bindings — see DawnResources.h/RHICreateGraphicsPipelineState in
	// DawnDynamicRHI.cpp), each FRHIShaderParameterResource::Index is a real
	// flattened WGSL @binding number, but NOT necessarily @group(0) — a
	// caller (like DawnRHITestMain's real-shader render path) can pass
	// resources belonging to more than one real @group in a single call, so
	// this now looks up each resource's real Group by its Binding number
	// (scanning the bound VS+PS's reflected ::Bindings — flattened binding
	// numbers are unique across a whole cooked shader, see HANDOFF.md
	// "Update 12", so this is unambiguous) and issues one
	// wgpuRenderPassEncoderSetBindGroup call per real group actually
	// touched, against CurrentPSO->BindGroupLayouts[Group] (one layout per
	// group — see the NOTE in DawnResources.h). Falls back to the old
	// single-@group(0) behaviour (trusting Param.Index directly, no lookup)
	// when the PSO has no reflection data at all, matching the Stage 1/2
	// hand-authored WGSL paths' fixed convention.
	// Inert PSO (null Pipeline — fallback material without cooked shaders):
	// its draws are skipped, so its parameters are irrelevant; it also has no
	// BindGroupLayouts (and possibly null VertexShader/PixelShader), so the
	// checkf below and FindGroupForBinding would abort/crash. Bail out early.
	if (CurrentPSO && !CurrentPSO->Pipeline) { return; }
	checkf(CurrentPSO && CurrentPSO->BindGroupLayouts.Num() > 0, TEXT("DawnRHI: RHISetShaderParameters requires RHISetGraphicsPipelineState to have run first"));
	if (InResourceParameters.Num() == 0 && InParametersData.Num() == 0)
	{
		return;
	}
	// Route each stage's resources to its OWN bind group: VS->group 0, PS->group 1
	// (the PS WGSL was remapped to @group(1) at create time). This stops the PS
	// bind-group from overwriting the VS's at @group(0) and losing the transform.
	[[maybe_unused]] const uint32 StageGroup = (Shader->GetFrequency() == SF_Pixel) ? 1u : 0u;
	if (DAWNRHI_VERBOSE_DIAG) { static uint32 _e=0; if(_e++<80){ UE_LOG(LogTemp, Warning, TEXT("SPFULL freq=%d res=%d params=%d pdata=%d"), (int)Shader->GetFrequency(), InResourceParameters.Num(), InParameters.Num(), InParametersData.Num()); for(const FRHIShaderParameterResource& R:InResourceParameters){ UE_LOG(LogTemp, Warning, TEXT("   SPFULLres idx=%u type=%d"), R.Index, (int)R.Type); } } }

	[[maybe_unused]] auto FindGroupForBinding = [this](uint32 Binding) -> uint32
	{
		for (const FDawnShaderBinding& B : CurrentPSO->VertexShader->Bindings)
		{
			if (B.Binding == Binding) { return B.Group; }
		}
		for (const FDawnShaderBinding& B : CurrentPSO->PixelShader->Bindings)
		{
			if (B.Binding == Binding) { return B.Group; }
		}
		return 0; // no reflection data (or an unreflected binding) -- Stage 2 fixed convention is always @group(0)
	};

	// BINDLESSPARAMS diag (material-albedo delivery hunt): a bindless-cooked
	// shader may deliver its textures through InBindlessParameters instead of
	// InResourceParameters — if the albedo arrives here, the fix is to fold
	// these into the same binding path.
	if (InBindlessParameters.Num() > 0)
	{
		static uint32 _blp = 0; ++_blp;
		if (_blp <= 16 || (_blp % 4000) == 0)
		{
			printf("DAWNBG BINDLESSPARAMS n=%d freq=%d:", InBindlessParameters.Num(), (int)Shader->GetFrequency());
			for (int32 Bi = 0; Bi < FMath::Min(InBindlessParameters.Num(), 8); ++Bi)
			{
				printf(" [idx=%u type=%d res=%p]", InBindlessParameters[Bi].Index, (int)InBindlessParameters[Bi].Type, (void*)InBindlessParameters[Bi].Resource);
			}
			printf(" (n=%u)\n", _blp);
			fflush(stdout);
		}
	}
	TMap<uint32, TArray<WGPUBindGroupEntry>> EntriesByGroup;
	for (const FRHIShaderParameterResource& Param : InResourceParameters)
	{
		// WNDR: a material draw can pass a NULL resource (a texture/SRV param that
		// falls back to a null default, e.g. materials whose HLSL-stage translation
		// failed and use the default material). Dereferencing it via the static_cast
		// below is an OOB crash. Skip it -> that binding stays unfilled (BGINCOMPLETE
		// drops the group harmlessly) instead of crashing the whole render.
		// UBDELIV ring (material-UB delivery hunt): record EVERY uniform-buffer
		// delivery — including NULLs, which the SPNULLRES skip below silently
		// hides — so MATMISS can print exactly what this PSO scope received.
		if (Param.Type == FRHIShaderParameterResource::EType::UniformBuffer && UBDelivRing.Num() < 48)
		{
			FString D = FString::Printf(TEXT("%u:"), Param.Index);
			if (!Param.Resource) { D += TEXT("NULL"); }
			else { D += static_cast<FDawnUniformBuffer*>(Param.Resource)->GetLayout().GetDebugName(); }
			UBDelivRing.Add(MoveTemp(D));
		}
		if (Param.Resource == nullptr) { static uint32 _nr=0; if(DAWNRHI_VERBOSE_DIAG && _nr++<24) UE_LOG(LogDawnRHI, Warning, TEXT("SPNULLRES idx=%u type=%d SKIP"), Param.Index, (int)Param.Type); continue; }
		WGPUBindGroupEntry Entry = {};
		Entry.binding = Param.Index;
		switch (Param.Type)
		{
		case FRHIShaderParameterResource::EType::UniformBuffer:
		{
			FDawnUniformBuffer* UB = static_cast<FDawnUniformBuffer*>(Param.Resource);
			Entry.buffer = UB->Buffer;
			Entry.size = UB->GetLayout().ConstantBufferSize;
			// UBRESTABLE: source of member resources at bind time (dedupe
			// consecutive re-adds across draws). Record ALL delivered UBs —
			// empty tables are skipped by TryUBTable but their names make the
			// MATMISS delivery diagnosis truthful.
			if (PendingUBRefs.Num() == 0 || PendingUBRefs.Last().GetReference() != UB) { PendingUBRefs.Add(UB); }
			// UBREBIND (black-world ROOT-CAUSE fix): mesh draws deliver their
			// per-draw uniform buffers (Primitive/Material/MobileDirectionalLight/
			// MobileReflectionCapture/...) through FRHIBatchedShaderParameters::
			// SetShaderUniformBuffer, whose Index is the PARAMETER-MAP position —
			// NOT the WGSL @binding number (proved live: the 384-byte
			// MobileDirectionalLight UB arrived at Index 0 and landed on
			// @binding(0), which is View(6752B) -> Dawn size error; and PRIMTRACE
			// showed Primitive real=0, dummy-zeroed -> LocalToWorld==0 -> every
			// scene vertex at origin -> black world). The UB's layout debug name
			// derives the exact WGSL var name (same rule as the static-UB inject),
			// so rebind each arriving UB to the reflected binding(s) carrying that
			// name — BOTH stages' (VS and PS reflect separate vars/bindings for a
			// shared UB; each gets an entry).
			if (CurrentPSO && (CurrentPSO->VertexShader || CurrentPSO->PixelShader))
			{
				const FString UBN = DawnDeriveShaderUBName(UB->GetLayout().GetDebugName());
				if (!UBN.IsEmpty())
				{
					const FDawnShaderBinding* Primary = nullptr;
					auto MatchStage = [&](const TArray<FDawnShaderBinding>& Bs)
					{
						for (const FDawnShaderBinding& B : Bs)
						{
							if (B.Kind != EDawnShaderBindingKind::UniformBuffer || !B.Name.Equals(UBN, ESearchCase::CaseSensitive)) { continue; }
							if (!Primary)
							{
								Primary = &B;
							}
							else if (B.Binding != Primary->Binding)
							{
								// Second stage's own binding for the same UB: add its entry directly.
								WGPUBindGroupEntry E2 = Entry;
								E2.binding = B.Binding;
								EntriesByGroup.FindOrAdd(B.Group).Add(E2);
							}
							break; // at most one match per stage's binding list
						}
					};
					if (CurrentPSO->VertexShader) { MatchStage(CurrentPSO->VertexShader->Bindings); }
					if (CurrentPSO->PixelShader)  { MatchStage(CurrentPSO->PixelShader->Bindings); }
					if (Primary && Primary->Binding != Param.Index)
					{
						static uint32 _rb=0;
						if (DAWNRHI_VERBOSE_DIAG && _rb++ < 32) { UE_LOG(LogDawnRHI, Warning, TEXT("UBREBIND %s: param idx=%u -> wgsl bind=%u grp=%u size=%u"), *UBN, Param.Index, Primary->Binding, Primary->Group, (uint32)Entry.size); }
						Entry.binding = Primary->Binding;
					}
					// UBDROP (the "bound with size 240 ... requires 608" frame-
					// poison fix): a UB whose derived name matches NO reflected
					// binding in EITHER stage does not belong to this pipeline's
					// interface (vertex-factory UBs whose layout name differs
					// from the WGSL var, stage-mismatched deliveries, ...).
					// Under the sequential-slot cook its raw Param.Index is a
					// meaningless small number that lands on an UNRELATED
					// binding — a min-binding-size validation error there
					// invalidates the WHOLE command buffer (frozen present).
					// Drop it: the real binding stays empty and the static/
					// resource-table/dummy fill provides a size-valid resource.
					if (!Primary && !UBN.IsEmpty())
					{
						static uint32 _ud = 0; ++_ud;
						if (_ud <= 16 || (_ud % 2000) == 0) { printf("DAWNBG UBDROP name=%s idx=%u size=%u — no reflected binding, dropped (n=%u)\n", TCHAR_TO_UTF8(*UBN), Param.Index, (uint32)Entry.size, _ud); fflush(stdout); }
						continue; // do not place it at a raw index
					}
				}
			}
			break;
		}
		case FRHIShaderParameterResource::EType::Texture:
		{
			FDawnTexture* Tex = static_cast<FDawnTexture*>(Param.Resource);
			Entry.textureView = Tex->View;
			// BINDFIX (frame-3 CreateBindGroup hang): validate the texture
			// against the reflected layout slot at this binding number. A view
			// of the wrong DIMENSION (cube texture on a texture_2d slot, or
			// vice versa) or wrong SAMPLE TYPE (depth/unfilterable-float
			// texture on a filterable Float slot) fails CreateBindGroup and
			// kills the whole pass. Skip the param instead — the slot stays
			// empty and FlushPendingBindGroups dummy-fills it with a view that
			// exactly matches the layout.
			if (CurrentPSO && (CurrentPSO->VertexShader || CurrentPSO->PixelShader))
			{
				const FDawnShaderBinding* RB = nullptr;
				auto FindRB = [&](const TArray<FDawnShaderBinding>& Bs) { for (const FDawnShaderBinding& Bi : Bs) { if (Bi.Binding == Param.Index) { RB = &Bi; break; } } };
				if (CurrentPSO->VertexShader) { FindRB(CurrentPSO->VertexShader->Bindings); }
				if (!RB && CurrentPSO->PixelShader) { FindRB(CurrentPSO->PixelShader->Bindings); }
				if (RB && RB->Kind == EDawnShaderBindingKind::Texture)
				{
					const FRHITextureDesc& TD = Tex->GetDesc();
					WGPUTextureViewDimension ActualDim = WGPUTextureViewDimension_2D;
					switch (TD.Dimension)
					{
					case ETextureDimension::Texture2DArray:   ActualDim = WGPUTextureViewDimension_2DArray;   break;
					case ETextureDimension::Texture3D:        ActualDim = WGPUTextureViewDimension_3D;        break;
					case ETextureDimension::TextureCube:      ActualDim = WGPUTextureViewDimension_Cube;      break;
					case ETextureDimension::TextureCubeArray: ActualDim = WGPUTextureViewDimension_CubeArray; break;
					default: break;
					}
					const bool bDepthFmt = (TD.Format == PF_DepthStencil || TD.Format == PF_ShadowDepth || TD.Format == PF_D24 || TD.Format == PF_R32_FLOAT);
					const bool bFloat32Fmt = (TD.Format == PF_R32_FLOAT || TD.Format == PF_G32R32F || TD.Format == PF_A32B32G32R32F);
					const char* Why = nullptr;
					if (ActualDim != RB->TexViewDim) { Why = "dim"; }
					else if (RB->TexSampleType == WGPUTextureSampleType_Float && (bDepthFmt || bFloat32Fmt)) { Why = "sampletype"; }
					else if (RB->TexSampleType == WGPUTextureSampleType_Depth && !bDepthFmt) { Why = "notdepth"; }
					if (Why)
					{
						static uint32 _dm = 0;
						if (_dm++ < 40)
						{
							printf("DAWNBG TEXMISMATCH(%s) bind=%u name=%s wantDim=%d wantST=%d actualDim=%d fmt=%d %ux%u SKIP->dummy\n",
								Why, Param.Index, TCHAR_TO_UTF8(*RB->Name), (int)RB->TexViewDim, (int)RB->TexSampleType,
								(int)ActualDim, (int)TD.Format, TD.Extent.X, TD.Extent.Y);
							fflush(stdout);
						}
						continue;
					}
				}
			}
			if (DAWNRHI_VERBOSE_DIAG) { static uint32 _tc=0; if(_tc++<24){ const FRHITextureDesc& D=Tex->GetDesc(); UE_LOG(LogDawnRHI, Warning, TEXT("TEXBIND bind=%u fmt=%d %ux%u mips=%u view=%d"), Param.Index, (int)D.Format, D.Extent.X, D.Extent.Y, D.NumMips, Tex->View?1:0); } }
			if (DAWNRHI_VERBOSE_DIAG) if (Tex->GetDesc().Format == PF_A8 && CurrentPSO && CurrentPSO->PixelShader) { static bool _dumped=false; if(!_dumped){ _dumped=true; const FString& W=CurrentPSO->PixelShader->WGSLSource; int32 from=0; int32 n=0; while(n<8){ int32 idx=W.Find(TEXT("textureSample"), ESearchCase::CaseSensitive, ESearchDir::FromStart, from); if(idx==INDEX_NONE) break; UE_LOG(LogDawnRHI, Warning, TEXT("WGSLSAMP[%d]: %s"), n, *W.Mid(idx, 180)); from=idx+13; ++n; } int32 ri=W.Find(TEXT("return"), ESearchCase::CaseSensitive, ESearchDir::FromEnd); if(ri!=INDEX_NONE){ UE_LOG(LogDawnRHI, Warning, TEXT("WGSLRET: %s"), *W.Mid(ri, 160)); } UE_LOG(LogDawnRHI, Warning, TEXT("WGSLLEN=%d"), W.Len()); } }
			break;
		}
		case FRHIShaderParameterResource::EType::Sampler:
		{
			FDawnSamplerState* Sampler = static_cast<FDawnSamplerState*>(Param.Resource);
			Entry.sampler = Sampler->Sampler;
			break;
		}
		case FRHIShaderParameterResource::EType::ResourceView:
		{
			FDawnShaderResourceView* SRV = static_cast<FDawnShaderResourceView*>(Param.Resource);
			if (DAWNRHI_VERBOSE_DIAG) { static uint32 _sc=0; if(_sc++<24) UE_LOG(LogDawnRHI, Warning, TEXT("SRVBIND bind=%u texview=%d buf=%d"), Param.Index, SRV->TextureView?1:0, SRV->Buffer?1:0); }
			if (SRV->TextureView)
			{
				Entry.textureView = SRV->TextureView;
			}
			else
			{
				Entry.buffer = SRV->Buffer;
				// SRVSIZE: size 0 in a WGPUBindGroupEntry means "0 bytes" and
				// fails CreateBindGroup — an unset BufferSize must mean the
				// whole buffer.
				Entry.size = SRV->BufferSize ? SRV->BufferSize : WGPU_WHOLE_SIZE;
				// SRVREBIND (bots-collapse fix, same disease UBREBIND cured for
				// uniform buffers): mesh-draw batched parameters deliver
				// FRHIShaderParameterResource::Index as the PARAMETER-MAP
				// position, NOT the WGSL @binding. The GPUSkin bone-matrix SRV
				// (WGSL: var<storage, read> GPUSkinVFBase_Common_BoneMatrices
				// @binding(4)) therefore landed on the wrong slot, was
				// kind-dropped, and the layout slot was dummy-filled with the
				// ZERO buffer -> every bone matrix zero -> all skinned vertices
				// collapse to one point (the "sliver" bots). SRVs carry no name
				// at the RHI boundary, so rebind by KIND: if Param.Index does
				// not hit a reflected STORAGE-buffer binding for this stage but
				// exactly ONE such binding exists, that binding is the target.
				if (CurrentPSO && (CurrentPSO->VertexShader || CurrentPSO->PixelShader))
				{
					const TArray<FDawnShaderBinding>* StageBs = (Shader->GetFrequency() == SF_Pixel)
						? (CurrentPSO->PixelShader  ? &CurrentPSO->PixelShader->Bindings  : nullptr)
						: (CurrentPSO->VertexShader ? &CurrentPSO->VertexShader->Bindings : nullptr);
					if (StageBs)
					{
						const FDawnShaderBinding* AtIndex = nullptr;
						const FDawnShaderBinding* SoleStorage = nullptr;
						int32 NumStorage = 0;
						for (const FDawnShaderBinding& Bi : *StageBs)
						{
							if (Bi.Binding == Param.Index) { AtIndex = &Bi; }
							if (Bi.Kind == EDawnShaderBindingKind::UniformBuffer && Bi.BufBindingType != WGPUBufferBindingType_Uniform)
							{
								++NumStorage;
								SoleStorage = &Bi;
							}
						}
						const bool bIndexIsStorage = AtIndex && AtIndex->Kind == EDawnShaderBindingKind::UniformBuffer && AtIndex->BufBindingType != WGPUBufferBindingType_Uniform;
						if (!bIndexIsStorage && NumStorage == 1 && SoleStorage)
						{
							static uint32 _srb = 0; ++_srb;
							if (_srb <= 12 || (_srb % 2000) == 0) { printf("DAWNBG SRVREBIND idx=%u -> bind=%u name=%s (n=%u)\n", Param.Index, SoleStorage->Binding, TCHAR_TO_UTF8(*SoleStorage->Name), _srb); fflush(stdout); }
							Entry.binding = SoleStorage->Binding;
						}
					}
				}
			}
			break;
		}
		case FRHIShaderParameterResource::EType::UnorderedAccessView:
		{
			FDawnUnorderedAccessView* UAV = static_cast<FDawnUnorderedAccessView*>(Param.Resource);
			if (UAV->TextureView)
			{
				Entry.textureView = UAV->TextureView;
			}
			else
			{
				Entry.buffer = UAV->Buffer;
				Entry.size = UAV->BufferSize;
			}
			break;
		}
		default:
			checkf(false, TEXT("DawnRHI Stage 2: unsupported shader parameter resource type %d"), (int32)Param.Type);
			continue;
		}
		// Use Entry.binding (possibly name-rebound above), not Param.Index.
		const uint32 Group = FindGroupForBinding(Entry.binding);
		EntriesByGroup.FindOrAdd(Group).Add(Entry);
	}

	// Loose global parameters ($Globals): UE passes the packed global-constant bytes as
	// InParametersData, with a per-member layout in InParameters (BufferIndex = the target
	// uniform-buffer @binding, ByteOffset = source offset in InParametersData, BaseIndex =
	// destination offset within the CB, ByteSize = size). Pack each BufferIndex into a
	// transient uniform buffer and bind it -- without this the shader's $Globals CB binding
	// is never provided, Dawn rejects the whole bind group ("Number of entries did not
	// match"), and (even if it didn't) the vertex transform / draw constants are missing.
	TArray<WGPUBuffer> TransientUBs;
	if (InParametersData.Num() > 0 && InParameters.Num() > 0)
	{
		TMap<uint16, uint32> BufSizes;
		for (const FRHIShaderParameter& P : InParameters)
		{
			uint32& Sz = BufSizes.FindOrAdd(P.BufferIndex);
			Sz = FMath::Max(Sz, (uint32)P.BaseIndex + (uint32)P.ByteSize);
		}
		for (const TPair<uint16, uint32>& BS : BufSizes)
		{
			// Over-allocate: UE reports only the members it set, but the shaders WGSL
			// uniform-buffer struct is padded larger (e.g. 48 used -> 64 required). A larger
			// buffer satisfies WebGPUs minBindingSize; the tail is zero-filled.
			const uint32 CbSize = Align(BS.Value + 256u, 16u);
			TArray<uint8> Cpu;
			Cpu.SetNumZeroed(CbSize);
			for (const FRHIShaderParameter& P : InParameters)
			{
				if (P.BufferIndex != BS.Key) { continue; }
				if ((uint32)P.ByteOffset + P.ByteSize <= (uint32)InParametersData.Num() && (uint32)P.BaseIndex + P.ByteSize <= CbSize)
				{
					FMemory::Memcpy(Cpu.GetData() + P.BaseIndex, InParametersData.GetData() + P.ByteOffset, P.ByteSize);
				}
			}
			if (DAWNRHI_VERBOSE_DIAG) { static uint32 _g=0; if(_g++<2 && CbSize>=64){ const float* F=(const float*)Cpu.GetData(); const int N=(int)(CbSize/4); for(int r=0;r<N && r<20;r+=4){ UE_LOG(LogTemp, Warning, TEXT("GLOBALSDIAG bind=%u fl%d [%.4f %.4f %.4f %.4f]"), (uint32)BS.Key, r, F[r],F[r+1],F[r+2],F[r+3]); } } }
			WGPUBufferDescriptor BD = {};
			BD.usage = WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst;
			BD.size = CbSize;
			WGPUBuffer UB = wgpuDeviceCreateBuffer(Owner->GetDevice(), &BD);
			wgpuQueueWriteBuffer(Owner->GetQueue(), UB, 0, Cpu.GetData(), CbSize);
			TransientUBs.Add(UB);
			WGPUBindGroupEntry E = {};
			E.binding = BS.Key;
			E.buffer = UB;
			E.size = CbSize;
			EntriesByGroup.FindOrAdd(FindGroupForBinding(BS.Key)).Add(E);
		}
	}

	// Accumulate this call's entries into the pending set (keyed by binding so a later
	// stage's call extends rather than replaces). The bind group is created at DRAW time in
	// FlushPendingBindGroups() from ALL the accumulated VS+PS calls.
	for (const TPair<uint32, TArray<WGPUBindGroupEntry>>& Pair : EntriesByGroup)
	{
		TMap<uint32, WGPUBindGroupEntry>& Dst = PendingBindEntries.FindOrAdd(Pair.Key);
		for (const WGPUBindGroupEntry& E : Pair.Value) { Dst.Add(E.binding, E); }
	}
	for (WGPUBuffer UB : TransientUBs) { PendingTransientUBs.Add(UB); }
}

void FDawnCommandContext::RHIDrawPrimitiveIndirect(FRHIBuffer* ArgumentBuffer, uint32 ArgumentOffset)
{
	checkNoEntry();
}

void FDawnCommandContext::RHIDrawIndexedPrimitive(FRHIBuffer* IndexBufferRHI, int32 BaseVertexIndex, uint32 FirstInstance, uint32 NumVertices, uint32 StartIndex, uint32 NumPrimitives, uint32 NumInstances)
{
	// Inert PSO (null Pipeline): skip the draw — see RHIDrawPrimitive.
	if (!CurrentPSO || !CurrentPSO->Pipeline) { ++GDawnFrameSkips; static uint32 _sk=0; ++_sk; if (_sk<=8 || (_sk%2000)==0) { printf("DAWNBG SKIPDRAW inert-PSO n=%u prims=%u\n", _sk, NumPrimitives); fflush(stdout); } return; }
	// Incomplete bind group: skip the draw so the Dawn "No bind group set"
	// validation error doesn't invalidate the whole command buffer and discard
	// the good draws with it (see RHIDrawPrimitive for the full rationale).
	if (!FlushPendingBindGroups())
	{
		static uint32 _bgs=0; ++_bgs;
		if (_bgs<=8 || (_bgs%500)==0) { UE_LOG(LogDawnRHI, Warning, TEXT("BGSKIPDRAW: RHIDrawIndexedPrimitive skipped on incomplete bind group (n=%u) — command buffer stays valid"), _bgs); }
		return;
	}
	if (DAWNRHI_VERBOSE_DIAG) { static uint32 dP=0,dI=0; if(bCurRTPresentable) dP++; else dI++; if(((dP+dI)%3000)==0) UE_LOG(LogTemp, Warning, TEXT("DRAWTGT backbuffer-draws=%u intermediate-draws=%u"), dP, dI); }
	checkf(ActiveRenderPass, TEXT("DawnRHI: RHIDrawIndexedPrimitive requires an active render pass"));
	// VTXRANGE: indexed draws — Dawn validates only INSTANCE-step buffer
	// ranges at encode (vertex indices aren't known), so pass NumVertices=0.
	if (CurrentPSO->bFragmentless && bCurPassHasColor) { ++GDawnFrameSkips; static uint32 _fsi=0; ++_fsi; if (_fsi<=8||(_fsi%2000)==0){ UE_LOG(LogDawnRHI, Warning, TEXT("FRAGSKIP: depth-only PSO indexed-drawn in a color pass — draw skipped (n=%u)"), _fsi); } return; }
	if (!BindVertexStreams(0, 0, FirstInstance, FMath::Max<uint32>(NumInstances, 1))) { ++GDawnFrameSkips; return; }
	// POSDUMP (speck diagnostic): for the first 4 MULTI-stream draws (mesh
	// vertex factories; Slate is single-stream), print every bound stream
	// slot's buffer handle/offset/size (slot 0 must be DISTINCT from 1/2/3)
	// and the slot-0 POSITION bytes as float3 @ stride 12 from the CPU-side
	// upload snapshot. Real mesh-local positions span tens-hundreds of units
	// and VARY per vertex; ~0/identical/[0,1]-normalized values mean the
	// wrong buffer is in slot 0.
	if (DAWNRHI_VERBOSE_DIAG)
	{
		extern const TArray<uint8>* DawnDiagGetVBSnapshot(void* WgpuBuf);
		static uint32 _posd = 0;
		const uint32 Mask = CurrentPSO->VertexStreamMask;
		if (_posd < 4 && (Mask & ~1u) != 0)
		{
			++_posd;
			UE_LOG(LogDawnRHI, Warning, TEXT("POSDUMP draw#%u mask=0x%x baseVtx=%d startIdx=%u prims=%u inst=%u"), _posd, Mask, BaseVertexIndex, StartIndex, NumPrimitives, NumInstances);
			for (uint32 S = 0; S < MaxVertexStreams && (Mask >> S) != 0; ++S)
			{
				if (!(Mask & (1u << S))) { continue; }
				FDawnBuffer* B = BoundVertexBuffers[S];
				UE_LOG(LogDawnRHI, Warning, TEXT("POSDUMP  slot%u buf=%p off=%u wgpuSize=%u"), S, B ? (void*)B->Buffer : nullptr, BoundVertexBufferOffsets[S], B ? B->WgpuSize : 0);
			}
			FDawnBuffer* P = BoundVertexBuffers[0];
			const TArray<uint8>* Snap = P ? DawnDiagGetVBSnapshot((void*)P->Buffer) : nullptr;
			if (Snap)
			{
				const uint32 Off = BoundVertexBufferOffsets[0];
				if (Off + 12 <= (uint32)Snap->Num())
				{
					const float* F = (const float*)(Snap->GetData() + Off);
					const int32 NV = FMath::Min<int32>(((uint32)Snap->Num() - Off) / 12, 6);
					for (int32 V = 0; V < NV; ++V) { UE_LOG(LogDawnRHI, Warning, TEXT("POSDUMP  v%d pos=[%.2f %.2f %.2f]"), V, F[V*3+0], F[V*3+1], F[V*3+2]); }
				}
				else { UE_LOG(LogDawnRHI, Warning, TEXT("POSDUMP  slot0 offset %u beyond %d-byte snapshot"), Off, Snap->Num()); }
			}
			else { UE_LOG(LogDawnRHI, Warning, TEXT("POSDUMP  slot0 NO SNAPSHOT (null buffer or filled via an unhooked path)")); }
			// Contrast: slot 1 (UV stream) head, raw floats — if slot 0's values
			// look like THESE, the streams are crossed.
			if ((Mask & 2u) && BoundVertexBuffers[1])
			{
				if (const TArray<uint8>* S1 = DawnDiagGetVBSnapshot((void*)BoundVertexBuffers[1]->Buffer))
				{
					if (S1->Num() >= 24) { const float* F = (const float*)S1->GetData(); UE_LOG(LogDawnRHI, Warning, TEXT("POSDUMP  slot1 raw f[0..5]=[%g %g %g %g %g %g]"), F[0],F[1],F[2],F[3],F[4],F[5]); }
				}
			}
		}
	}
	// CLIPPROBE (invisible-world fork test): CPU-replicate the VS position
	// math for sampled multi-stream (world-mesh) draws — see DawnDynamicRHI.cpp.
	if ((CurrentPSO->VertexStreamMask & ~1u) != 0 && NumPrimitives >= 50 && BoundVertexBuffers[0])
	{
		extern void DawnDiagClipProbe(void* Slot0WgpuBuf, uint32 Slot0Offset, uint32 Stride, uint32 NumPrims);
		DawnDiagClipProbe((void*)BoundVertexBuffers[0]->Buffer, BoundVertexBufferOffsets[0], CurrentPSO->StreamStrides[0], NumPrimitives);
	}
	FDawnBuffer* IndexBuffer = static_cast<FDawnBuffer*>(IndexBufferRHI);
	const WGPUIndexFormat IndexFormat = (IndexBuffer->GetStride() == 2) ? WGPUIndexFormat_Uint16 : WGPUIndexFormat_Uint32;
	// STRIPIDX: WebGPU bakes stripIndexFormat into strip pipelines, and an
	// indexed strip draw whose bound index format mismatches (or a strip
	// pipeline with Undefined) is a Dawn validation error that invalidates the
	// WHOLE command buffer — trail/ribbon particle draws froze the game
	// in-match. Bind the PSO variant matching THIS draw's index width; if the
	// matching variant doesn't exist, skip just this draw (STRIPSKIP guard).
	if (CurrentPSO->PrimitiveType == PT_TriangleStrip)
	{
		if (IndexFormat == WGPUIndexFormat_Uint32)
		{
			if (!CurrentPSO->PipelineStrip32)
			{
				static uint32 _ss=0; ++_ss;
				if (_ss<=12 || (_ss%2000)==0) { UE_LOG(LogDawnRHI, Warning, TEXT("STRIPSKIP: 32-bit indexed strip draw but the PSO has no Uint32 strip variant — draw skipped, command buffer stays valid (n=%u)"), _ss); }
				return;
			}
			if (!bStripAltPipelineBound)
			{
				wgpuRenderPassEncoderSetPipeline(ActiveRenderPass, CurrentPSO->PipelineStrip32);
				bStripAltPipelineBound = true;
			}
		}
		else if (bStripAltPipelineBound)
		{
			wgpuRenderPassEncoderSetPipeline(ActiveRenderPass, CurrentPSO->Pipeline);
			bStripAltPipelineBound = false;
		}
	}
	wgpuRenderPassEncoderSetIndexBuffer(ActiveRenderPass, IndexBuffer->Buffer, IndexFormat, 0, WGPU_WHOLE_SIZE);
	// POSDUMP2 (sliver hunt, printf edition): for the first multi-stream mesh
	// draws print the slot-0 (position) buffer identity + the actual float3
	// data captured at its upload. Real mesh-local positions vary and span
	// tens-hundreds of units; zeros/garbage = the upload or binding is wrong.
	{
		extern const TArray<uint8>* DawnDiagGetVBSnapshot(void* WgpuBuf);
		static uint32 _pd2 = 0;
		if (_pd2 < 8 && CurrentPSO && (CurrentPSO->VertexStreamMask & ~1u) != 0 && NumPrimitives >= 50)
		{
			++_pd2;
			FDawnBuffer* B0 = BoundVertexBuffers[0];
			const TArray<uint8>* Snap = B0 ? DawnDiagGetVBSnapshot((void*)B0->Buffer) : nullptr;
			printf("DAWNBG POSDUMP2 #%u mask=0x%x baseVtx=%d startIdx=%u prims=%u idxStride=%u slot0buf=%p off=%u size=%u snap=%d\n",
				_pd2, CurrentPSO->VertexStreamMask, BaseVertexIndex, StartIndex, NumPrimitives,
				IndexBuffer->GetStride(), B0 ? (void*)B0->Buffer : nullptr, B0 ? BoundVertexBufferOffsets[0] : 0,
				B0 ? B0->WgpuSize : 0, Snap ? Snap->Num() : -1);
			if (Snap && Snap->Num() >= 24)
			{
				const float* F = (const float*)Snap->GetData();
				printf("DAWNBG POSDUMP2 #%u v0=[%.2f %.2f %.2f] v1=[%.2f %.2f %.2f]\n", _pd2, F[0], F[1], F[2], F[3], F[4], F[5]);
			}
			fflush(stdout);
		}
	}
	// PRIMTYPE fix: indices per primitive follow the PSO's primitive type
	// (same formula as vertices) — was hardcoded *3.
	const uint32 IndexCount = DawnVertexCountForPrimitives(CurrentPSO->PrimitiveType, NumPrimitives);
	wgpuRenderPassEncoderDrawIndexed(ActiveRenderPass, IndexCount, FMath::Max<uint32>(NumInstances, 1), StartIndex, BaseVertexIndex, FirstInstance);
	if (bCurRTPresentable && bCurPassHasColor) { ++GDawnFrameDrawsBB; } else { ++GDawnFrameDrawsInt; }
}

void FDawnCommandContext::RHIDrawIndexedPrimitiveIndirect(FRHIBuffer* IndexBuffer, FRHIBuffer* ArgumentBuffer, uint32 ArgumentOffset)
{
	checkNoEntry();
}

void FDawnCommandContext::RHISetDepthBounds(float MinDepth, float MaxDepth)
{
	// no-op (WebGPU manages barriers automatically; others are non-essential to the UI render path)
}

void FDawnCommandContext::RHICopyTexture(FRHITexture* SourceTexture, FRHITexture* DestTexture, const FRHICopyTextureInfo& CopyInfo)
{
	checkNoEntry();
}

void FDawnCommandContext::RHICopyBufferRegion(FRHIBuffer* DestBuffer, uint64 DstOffset, FRHIBuffer* SourceBuffer, uint64 SrcOffset, uint64 NumBytes)
{
	checkNoEntry();
}

// RHISetBoundShaderState / RHISetDepthStencilState / RHISetRasterizerState /
// RHISetBlendState / RHIEnableDepthBoundsTest / RHISetComputeShader removed —
// see the note in DawnCommandContext.h (they belong to IRHICommandContextPSOFallback).


void FDawnCommandContext::RHICopyToStagingBuffer(FRHIBuffer* /*SourceBufferRHI*/, FRHIStagingBuffer* DestinationStagingBufferRHI, uint32 /*InOffset*/, uint32 InNumBytes)
{
	// No GPU->CPU readback in DawnRHI: hand back a zero-filled buffer of the
	// requested size so GPUMessage-style readbacks report empty (correct: no
	// GPU compute ran to write anything). Prevents the readback-poll hang.
	void* Ptr = DestinationStagingBufferRHI->Lock(0, InNumBytes);
	if (Ptr && InNumBytes)
	{
		FMemory::Memzero(Ptr, InNumBytes);
	}
	DestinationStagingBufferRHI->Unlock();
}

void FDawnCommandContext::RHIWriteGPUFence(FRHIGPUFence* /*FenceRHI*/)
{
	// FDawnGPUFence::Poll() is always ready (single-threaded, work already
	// submitted), so there is nothing to signal here.
}
