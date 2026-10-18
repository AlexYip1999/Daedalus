# RHI Architecture Research: sokol_gfx, Flax Engine, bgfx

Confidence labels: **VERIFIED** = I successfully fetched and read the page.
**SEARCH-RESULT-ONLY** = URL appeared in search results but I did not read it.
**UNVERIFIED** = not confirmed by any source I read.

---

## A) sokol_gfx (floooh/sokol)

### A1. `sokol_gfx.h` header comment block (current master)
URL: https://cdn.jsdelivr.net/gh/floooh/sokol/sokol_gfx.h
Confidence: **VERIFIED** (`raw.githubusercontent.com` failed repeatedly; this jsDelivr mirror of the same file succeeded)

Summary: The header self-describes as "sokol_gfx.h -- simple 3D API wrapper". Its design philosophy is stated negatively in a literal "sokol_gfx DOES NOT:" block — it does not "create a window, swapchain or the 3D-API context/device", does not "present the rendered frame", and does not "provide a unified shader language, instead 3D-API-specific shader source-code or shader-bytecode must be provided". Backends are selected at compile time (`SOKOL_GLCORE`, `SOKOL_GLES3`, `SOKOL_D3D11`, `SOKOL_METAL`, `SOKOL_WGPU`, `SOKOL_VULKAN`, `SOKOL_DUMMY_BACKEND`). Resources are created by `sg_make_buffer/image/view/sampler/shader/pipeline` and return 32-bit handles, not pointers; the id is "split into a 16-bit pool index in the lower bits, and a 16-bit 'generation counter' in the upper bits" so dangling accesses are detectable, and ids are "wrapped into a strongly-typed struct so that trying to pass an incompatible resource id is a compile error".

### A2. The `sg_pipeline` model
URL: https://cdn.jsdelivr.net/gh/floooh/sokol/sokol_gfx.h
Confidence: **VERIFIED** (same document as A1)

Summary: The resource-id comment defines `sg_pipeline` as "associated shader and vertex-layouts, and render states" — i.e. one object holding the whole render-state bundle, created once via `sg_pipeline sg_make_pipeline(const sg_pipeline_desc*)` and applied with `sg_apply_pipeline(sg_pipeline pip)`. A compute pipeline reuses the same object type and is created by "setting the .compute creation parameter to true and not defining any 'render state'": `sg_make_pipeline(&(sg_pipeline_desc){ .compute = true, .shader = compute_shader })`. Note: the header calls *buffers and images* "immutable" (`desc.usage.immutable = true`, unsealed/seal lifecycle) — it does **not** use the word "immutable" for pipeline objects, so the "immutable pipeline" phrasing is the task's, not the source's.

### A3. The `sg_bindings` model
URL: https://cdn.jsdelivr.net/gh/floooh/sokol/sokol_gfx.h
Confidence: **VERIFIED** (same document as A1)

Summary: Binding is a separate call from pipeline application: "fill an sg_bindings struct with the resource bindings for the next draw- or dispatch-call (0..N vertex buffers, 0 or 1 index buffer, 0..N views, 0..N samplers), and call `sg_apply_bindings(const sg_bindings* bindings)`". Documented usage restrictions are enforced by an internal validation layer: "in a compute pass, no vertex- or index-buffer bindings can be used, and in render passes, no storage-image bindings are allowed". The header's own sample code shows the struct's fields as slot-indexed arrays plus loose handles: `.vertex_buffers[0] = ...`, `.index_buffer = ...`, `.views[VIEW_tex] = tex_view`, `.samplers[SMP_smp] = smp`.

### A4. sokol README (vendored 2019 copy)
URL: https://gitea.com/awtk/awtk/raw/branch/master/3rd/sokol/README.md
Confidence: **VERIFIED** — but this is a *stale vendored copy* (latest entry 08-Sep-2019), not the live README

Summary: Describes sokol as "Minimalistic STB-style cross-platform single-file-libs written in C", with sokol_gfx.h a "simple, modern wrapper around GLES2/WebGL, GLES3/WebGL2, GL3.3, D3D11 and Metal" providing "buffers, images, shaders, pipeline-state-objects and render-passes", which "does *not* handle window creation or 3D API context initialization" and "does *not* provide shader dialect cross-translation". It also records the design pivot that produced the current two-call model: on 12-Jan-2019 "sg_apply_draw_state() has been replaced with sg_apply_pipeline() and sg_apply_bindings()" and "the sg_draw_state struct has been replaced with sg_bindings".

---

## B) Flax Engine (FlaxEngine/FlaxEngine)

### B1. `GPUDevice.h`
URL: https://git.flaxengine.com/Flax/FlaxEngine/raw/branch/master/Source/Engine/Graphics/GPUDevice.h
Confidence: **VERIFIED**

Summary: `GPUDevice` is "Graphics device object for rendering on GPU", declared `API_CLASS(Sealed, NoSpawn) ... : public ScriptingObject` with a singleton `static GPUDevice* Instance`. It owns device-level state (`DeviceState` enum: Missing/Created/Ready/Removed/Disposing/Disposed), capability queries (`GetRendererType()`, `GetShaderProfile()`, `GetFeatureLevel()`, `GetAdapter()`, `Limits`), and a critical-section `Locker`. Resource creation is a set of pure-virtual backend factories: `CreateTexture`, `CreateShader`, `CreatePipelineState`, `CreateBuffer`, `CreateSampler`, `CreateVertexLayout`, `CreateSwapChain`, `CreateConstantBuffer`. It also tracks live resources (`AddResource`/`RemoveResource`, `GetResources()`, `GetMemoryUsage()`) and owns frame lifecycle hooks `DrawBegin`/`RenderBegin`/`RenderEnd`/`DrawEnd` plus `WaitForGPU()`.

### B2. `GPUContext.h`
URL: https://git.flaxengine.com/Flax/FlaxEngine/raw/branch/master/Source/Engine/Graphics/GPUContext.h
Confidence: **VERIFIED**

Summary: "Interface for GPU device context that can record and send graphics commands to the GPU in a sequence." Binding is by **explicit integer slot**, not by name: `BindSR(int32 slot, GPUResourceView*)`, `BindUA(int32 slot, GPUResourceView*)`, `BindCB(int32 slot, GPUConstantBuffer*)`, `BindSampler(int32 slot, GPUSampler*)`, plus `BindVB(Span<GPUBuffer*>&, const uint32* offsets, GPUVertexLayout*)` and `BindIB(GPUBuffer*)`. Pipeline state is applied with `SetState(GPUPipelineState*)`. Notably, unlike sokol and bgfx, Flax *does* expose explicit synchronisation: `virtual void SetResourceState(GPUResource*, uint64 state, int32 subresource = -1)`, `virtual void Transition(GPUResource*, GPUResourceAccess)`, `virtual void MemoryBarrier()`, and `virtual void OverlapUA(bool end)`.

### B3. `GPUPipelineState.h`
URL: https://git.flaxengine.com/Flax/FlaxEngine/raw/branch/master/Source/Engine/Graphics/GPUPipelineState.h
Confidence: **VERIFIED**

Summary: Documented as "Describes full graphics pipeline state within single object." Its nested `struct Description` aggregates depth state (`DepthEnable`, `DepthWriteEnable`, `DepthClipEnable`, `DepthBoundsEnable`, `DepthFunc`), stencil state (`StencilEnable`, `StencilReadMask`, `StencilWriteMask`, `StencilFunc`, `StencilFailOp`, `StencilDepthFailOp`, `StencilPassOp`), all five shader stages as separate typed program pointers (`VS`,`HS`,`DS`,`GS`,`PS` of type `GPUShaderProgram*`), and raster/blend state (`PrimitiveTopology`, `Wireframe`, `CullMode`, `BlendMode`). Static presets exist: `Description::Default`, `DefaultNoDepth`, `DefaultFullscreenTriangle`. Created via `virtual bool Init(const Description& desc)`.

### B4. `GPUShader.h` (note: not at `Graphics/GPUShader.h`)
URL: https://git.flaxengine.com/Flax/FlaxEngine/raw/branch/master/Source/Engine/Graphics/Shaders/GPUShader.h
Confidence: **VERIFIED**

Summary: `GPUShader` is "The GPU resource with shader programs that can run on the GPU". It is a per-stage *container*: it holds `Dictionary<uint32, GPUShaderProgram*> _shaders` and `GPUConstantBuffer* _constantBuffers[GPU_MAX_CB_BINDED]`, and exposes `GetVS/GetHS/GetDS/GetGS/GetPS/GetCS(name, permutationIndex)` plus `GetCB(int32 slot)`. So the task's pairing of `GPUShader` with `GPUPipelineState` is real but asymmetric: the pipeline state references `GPUShaderProgram*` per stage, while `GPUShader` is the compiled-shader resource those programs are pulled from.

### B5. Flax docs — "Graphics API"
URL: https://docs.flaxengine.com/manual/graphics/shaders/graphics-api.html
Confidence: **VERIFIED**

Summary: Flax "wraps the underlaying graphics backend API with a thin abstraction layer", and "The API is low-level and object-oriented, as it contains most common types such as GPUDevice, GPUContext, GPUTexture, GPUBuffer, GPUShader, GPUPipelineState". The descriptor model is stated directly: "Flax uses GPUPipelineState objects that wrap the whole graphics pipeline state into a single descriptor representation used by the GPU driver to optimize the render state switches", and "GPU pipeline uses slot-based binding model which is explicit and has low-overhead characteristic", where "The binding slots are global to all shader stages (vertex, pixel, compute, etc.)". Supported backends listed: DirectX 11 (10/10.1 fallback), DirectX 12, Vulkan, WebGPU, Null, Platform native.

---

## C) bgfx (bkaradzic/bgfx)

### C1. Handle / ID model
URL: https://cdn.jsdelivr.net/gh/bkaradzic/bgfx/include/bgfx/bgfx.h
Confidence: **VERIFIED**

Summary: Handles are generated by a macro: `#define BGFX_HANDLE(_name) struct _name { uint16_t idx; }; inline bool isValid(_name _handle) { return bgfx::kInvalidHandle != _handle.idx; }`, with `constexpr uint16_t kInvalidHandle = UINT16_MAX`. The generated handle types include `TextureHandle`, `VertexBufferHandle`, `IndexBufferHandle`, `DynamicVertexBufferHandle`, `DynamicIndexBufferHandle`, `IndirectBufferHandle`, `FrameBufferHandle`, `ProgramHandle`, `ShaderHandle`, `UniformHandle`, `VertexLayoutHandle`, `OcclusionQueryHandle`. A unified `struct BufferHandle` also exists — `uint16_t idx; uint16_t type;` with `enum Enum { DynamicIndexBuffer, DynamicVertexBuffer, IndexBuffer, IndirectBuffer, VertexBuffer, Count }` and implicit converting constructors from each specific buffer handle type. This file is banner-marked "AUTO GENERATED! DO NOT EDIT! ( source : temp.bgfx.hpp )".

### C2. Uniform / texture binding model
URLs: https://cdn.jsdelivr.net/gh/bkaradzic/bgfx/include/bgfx/bgfx.h and https://bkaradzic.github.io/bgfx/bgfx.html
Confidence: **VERIFIED** (both)

Summary: Uniforms are name-based handles resolved at creation, then set by handle: `void setUniform(UniformHandle _handle, const void* _value, uint16_t _num = 1)` and `void setUniformRef(...)`, the latter documented as "the data is not copied immediately; the renderer reads it from `_value` at frame render time". The header defines `struct UniformType { enum Enum { Sampler, End, Vec4, Mat3, Mat4, Count }; }` and `struct UniformFreq { enum Enum { Draw, View, Frame, Count }; }`. The published API reference confirms a creation function whose mangled name `_CPPv4N4bgfx13createUniformEPKcN11UniformType4EnumE8uint16_t` decodes to `createUniform(const char*, UniformType::Enum, uint16_t)`, alongside `getUniformInfo()` and `destroy(UniformHandle)`. Textures are bound via `setTexture(...)` overloads on `Encoder`, and buffers via `setVertexBuffer`/`setIndexBuffer` overloads; resource creation/destruction uses overloaded `create*`/`destroy()` free functions per handle type.

### C3. `setState` bitmask model
URLs: https://cdn.jsdelivr.net/gh/bkaradzic/bgfx/include/bgfx/bgfx.h and https://bkaradzic.github.io/bgfx/bgfx.html
Confidence: **VERIFIED** (both)

Summary: Render state is a single 64-bit bitmask passed to one call: `void setState(uint64_t _state, uint32_t _rgba = 0)` on `Encoder`. Parameterised sub-states are packed into the same mask via macros the docs list explicitly: `BGFX_STATE_ALPHA_REF(_ref)`, `BGFX_STATE_POINT_SIZE(_size)`, `BGFX_STATE_BLEND_FUNC(_src, _dst)`, `BGFX_STATE_BLEND_FUNC_SEPARATE(_srcRGB, _dstRGB, _srcA, _dstA)`, `BGFX_STATE_BLEND_EQUATION(_equation)`, `BGFX_STATE_BLEND_EQUATION_SEPARATE(_equationRGB, _equationA)`, with `BGFX_STATE_BLEND_EQUATION_ADD` applied when no other blend equation is given. Stencil and scissor are separate calls (`setStencil`, `setScissor`). The same `setState` also exists as a legacy free function: the internals page notes "Encoder 0 is special: it is the 'default encoder' used by the legacy non-encoder API (`bgfx::setState`, `bgfx::submit`, etc.)".

### C4. "No explicit barriers" / hidden resource transitions
URL: https://bkaradzic.github.io/bgfx/internals.html
Confidence: **VERIFIED** for the quoted statements; the specific phrase "no explicit barriers" is **UNVERIFIED** (see GAPS)

Summary: bgfx documents a declarative model: "bgfx uses a **declarative API**: the user declares views, their render targets, clear parameters, and transforms up front, then submits draw calls in any order", with "sort-based draw call bucketing" assigning each draw a 64-bit sort key and radix-sorting on the render thread, so "the order in which draw calls are submitted does not necessarily match the order in which they are rendered". Resource work is deferred: "Any API call starting with `bgfx::create*`, `bgfx::destroy*`, `bgfx::update*`, or `bgfx::alloc*` is considered part of the Resource API", and "Resource handles (TextureHandle, VertexBufferHandle, etc.) are returned immediately on creation and can be used in draw calls right away, even though the GPU resource may not yet exist. The render thread will process the creation command before it processes any draw calls that reference the handle." That ordering guarantee is the documented substitute for user-visible resource-state transitions — but the page never uses the words "barrier" or "resource state transition", and no barrier- or transition-named API appears in `bgfx.h` (contrast Flax, which does have `MemoryBarrier`/`Transition`).

---

## GAPS

- **sokol_gfx blog posts not read.** I did not successfully fetch any `floooh.github.io` post. The URL https://floooh.github.io/2019/01/12/sokol-apply-pipeline.html is named inside the README I verified, and http://floooh.github.io/2017/07/29/sokol-gfx-tour.html is named there too, but I never opened either — their content is **UNVERIFIED**. The "why deliberately thin" rationale is therefore supported only by the negative "DOES NOT" list in the header and the README bullets, not by an author essay.
- **deepwiki.com was unreadable.** https://deepwiki.com/bkaradzic/bgfx/2.1-api-reference and https://deepwiki.com/bkaradzic/bgfx/2.3-resource-management both returned an HTTP 200 body whose entire content was a JavaScript loading shell ("Loading..."). I did not read them and report nothing from them. I did not attempt the Flax or sokol deepwiki pages.
- **`bgfx::createBuffer` returning `bgfx::BufferHandle` is NOT VERIFIED.** I confirmed `struct BufferHandle` exists and is a tagged `{idx, type}` handle, but the free-function region of `bgfx.h` was truncated on every fetch attempt. The creation calls I *did* verify in the API reference are `createVertexBuffer`, `createDynamicVertexBuffer`, `createIndexBuffer`, `createDynamicIndexBuffer`, `createIndirectBuffer`, `createTexture2D/3D/Cube`, `createFrameBuffer`, `createOcclusionQuery`. Do not assert a `createBuffer` signature.
- **sokol "immutable pipeline" wording is not sourced.** `sokol_gfx.h` applies "immutable" to buffer/image *content* usage, not to pipeline objects. The verified claim is only that `sg_pipeline` bundles shader + vertex layouts + render states and is created once.
- **bgfx "no explicit barriers" is an inference, not a citation.** No bgfx page I read states it in those terms. What is cited is deferred resource commands plus the render-thread ordering guarantee, and the absence of any barrier/transition call in `bgfx.h`.
- **Flax `GPUShaderProgram` not inspected.** `GPUPipelineState::Description` references `GPUShaderProgramVS/HS/DS/GS/PS`, but I did not fetch `GPUShaderProgram.h`, so their internals are **UNVERIFIED**.
- **Version skew.** The sokol README copy is a 2019 snapshot while `sokol_gfx.h` is current master; the bgfx API reference is versioned 1.146.9292. The Flax 404 for `Graphics/GPUShader.h` also shows path assumptions in the task were slightly off.
- **`raw.githubusercontent.com` and bare `github.com` blob fetches failed consistently** in this environment (as predicted). Working substitutes used: `cdn.jsdelivr.net/gh/<owner>/<repo>/<path>` and `git.flaxengine.com/.../raw/branch/master/...`.
