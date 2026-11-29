# Shaders: NV2A vertex programs, their bgfx counterparts, and how one is proven

Written 2026-10-18. The shader part of the graphics plan ([graphics-backend.md](graphics-backend.md), section 2,
"Getting the shader semantics without vendor code"): the game's 17 NV2A vertex programs are hand-written as bgfx
vertex shaders, and each one is checked per vertex against our own CPU interpreter of the NV2A program, the way
[`tools/equiv.py`](equivalence.md) checks a C++ function against the original.

```sh
PY=build/venv/bin/python
$PY tools/nv2a_vp.py list                       # the 17 programs in the player's XBE: shapes, registers, ops
$PY tools/nv2a_vp.py census                     # the census table below
$PY tools/nv2a_vp.py dis skin                   # a listing, on this machine only (never commit one)
$PY tools/nv2a_vp.py asm prog.vp -o prog.bin    # our own text form back into microcode
$PY tools/shader_equiv.py src/platform/sdl/pddi/shaders/vp/vs_vp_skin_onebone.sc            # prove a shader
$PY tools/shader_equiv.py SRC.sc PROGRAM --inputs 3000 --json                              # for a batch
$PY tools/xps.py prove                          # G5: the 20 framebuffer-effects pixel programs vs shaders/fx/
$PY tools/d3d_ff.py prove                       # G5: vs_vp_ff.sc vs the Direct3D 8 fixed-function reference
$PY tools/d3d_combiner.py prove                 # G5: the 100 combiner keys vs the texture-stage reference
$PY -m unittest discover -s tests/shaders -v    # 65 tests (verdict tests need shaderc; game ones the XBE)
```

Prerequisites: bgfx's sources and shaderc (`tools/wine_gfx.py fetch`, `tools/wine_gfx.py shaderc`) and the
player's XBE at `isos/extracted/default.xbe`. Pure Python; nothing to install.

## Clean room

- The format notes below are in our own words, from public descriptions of the NV20-family vertex program engine
  (community documentation of the 128-bit instruction word, such as the xboxdevwiki and envytools/nouveau notes)
  and Microsoft's public Direct3D 8 `vs.1.1` documentation for what each operation computes, and **checked against
  our own observation of the game's programs** (listed under each item). xemu and Cxbx-Reloaded may be read for
  understanding; nothing is copied from them (GPL/LGPL). No XDK or NVIDIA material.
- The programs are game data. `nv2a_vp.py` reads them from the player's XBE at run time; their bytes and listings
  stay on the developer's machine (`build/`). Tracked files hold only summaries and statistics (the census) and
  our hand-written shaders, which have the status of an `equivalent/` source: our code, written against the
  game's behaviour.
- The addresses of the 17 programs come from our verified source of the registry that names them
  (`FUN_00329430`, its block in [src/platform/xbox/pure3d/d3dSimpleShader.cpp](../src/platform/xbox/pure3d/d3dSimpleShader.cpp)).

## Format notes

**Blob.** A 4-byte header, then 16 bytes per instruction. Header: low byte `0x78` (the type), next byte `0x20`,
high 16 bits the instruction count (observed: all 17). The last instruction, and only it, has the end flag
(observed: all 17).

**Instruction.** Four little-endian dwords; dword 0 is zero in every game instruction. Two units execute side by
side: the **MAC** (vector: `mov mul add mad dp3 dph dp4 dst min max slt sge arl`) and the **ILU** (scalar and
special functions: `mov rcp rcc rsq exp log lit`). Fields (`nv2a_vp.FIELDS` is the full table):

| dword | bits | field |
|---|---|---|
| 1 | 25-27 / 21-24 | ILU operation / MAC operation |
| 1 | 13-20 | the constant register this instruction reads (0..191) |
| 1 | 9-12 | the input register this instruction reads (v0..v15) |
| 1, 2 | | operand A: negate, 4 x 2-bit swizzle, temp register, mux |
| 2 | | operand B: the same |
| 2, 3 | | operand C: the same, its temp register split across dwords 2 and 3 |
| 3 | 24-27 / 20-23 / 16-19 | MAC temp write mask / temp register / ILU temp write mask (bit 3 = x .. bit 0 = w) |
| 3 | 12-15, 11, 3-10, 2 | output write mask; output (1) or constant (0) write; output register; result from MAC (0) or ILU (1) |
| 3 | 1 / 0 | constant index relative to `a0.x` / end flag |

- **Operands** select a temporary (mux 1), *the* input register of the instruction (2) or *the* constant register
  (3): one input and one constant per instruction, shared by every operand that names one. Unused operands read
  the input with swizzle `xyzw` in the game's encoding (observed).
- **Which operands each operation reads:** `mov`/`arl` A; `mul dp3 dph dp4 dst min max slt sge` A and B; `add`
  **A and C** (observed: every game `add` has C set and B idle); `mad` A, B, C. The ILU reads **C** (observed:
  every ILU-only instruction has A and B idle). So `add`/`mad` and a paired ILU operation share operand C; the
  assembler rejects a pair that needs two different C values.
- **Paired ILU results go to r1.** When both units are busy, the ILU's temporary write goes to r1, not to the
  instruction's temp register (observed: game pairs write the MAC and ILU masks to the same temp field with
  overlapping masks, e.g. 15 and 8, and the code that follows reads the ILU result from r1).
- **Registers.** r0-r11 temporaries; reading r12 returns the position written so far (`oPos`); outputs `oPos` (0),
  `oD0` (3), `oD1` (4), `oFog` (5), `oPts` (6), `oB0`/`oB1` (7, 8), `oT0`-`oT3` (9-12). One output write per
  instruction. No game program writes a constant register (observed). Constants are numbered 0..191 in the
  hardware; Direct3D's `c0` is hardware `c96`. **The game's `SetVertexShaderConstant` call sites pass hardware
  numbers** (lights at `0x7e + 3i` = c126.., read by `simple_proximity` as c126..).
- **Address register.** `arl a0.x, src` sets a0 = floor(src.x); `c[a0.x + n]` reads constant n + a0. The game
  scales a normalised byte holding 3 x bone by 256, not 255: floor(b/255 x 256) = b for every b < 255, so the
  conversion survives rounding (and 255 x would also be exact in float32 for every byte, checked).
- **Screen-space epilogue.** Every game program ends with `mul oPos.xyz, r12, c58` / `mad oPos.xyz, r12, r1.x,
  c59` with `r1.x = rcc(r12.w)` computed somewhere before (observed: all 17): oPos.xyz = clip.xyz x c58 / clip.w +
  c59, with c58/c59 the viewport scale and offset (set by the graphics runtime, not by the game). A bgfx shader
  returns the clip-space position in `gl_Position` and the viewport transform is fixed function, so the comparison
  uses oPos as it is just before the first instruction that rewrites an already-written oPos component
  (`nv2a_vp.screen_epilogue`, `run(position="clip")`).

**Semantics** (vs.1.1 definitions; scalar ILU results are replicated to all components; all sources are read
before either unit writes): `dp3`/`dp4` dot products; `dph` = a.xyz . b.xyz + b.w; `dst` = (1, a.y b.y, a.z, b.w);
`slt`/`sge` 1.0 or 0.0 per component; `rcp` 1/x (`rcp(1) = 1` exactly); `rcc` 1/x with the magnitude clamped to
[5.42101e-20, 1.884467e+19], sign kept; `rsq` 1/sqrt(|x|); `exp` (2^floor(x), x - floor(x), 2^x, 1) at partial
precision; `log` (floor(log2|x|), |x| / 2^floor(log2|x|), log2|x|, 1) at partial precision; `lit` (1, max(x, 0),
x > 0 and y > 0 ? y^clamp(w, -128, 128) : 0, 1). The game uses `rcp rsq rcc lit` and never `exp`, `log`, `dph`,
`dst` or `slt` (census below).

**Precision we do not know.** The NV2A's own accuracy for `rcp`/`rsq`/`rcc`/`lit` and its rounding mode are not
publicly documented; the interpreter computes the correctly rounded float32 result and the tolerance (below)
allows any implementation within a few ulps of it. Also open: whether the NV2A computes `0 x inf = 0` (the fuzzer
avoids infinities; a vertex whose reference output is not finite is skipped), whether `arl` adds a bias before
flooring (every game use floors a value at least 1/255 away from an integer), and the exact `rcc` bounds (no game
vertex gets near them).

## Census

From `tools/nv2a_vp.py census` (registers and counts only; "selected by" and "constants from" are from our
verified sources; "data needs it" from a scan of all 1,436 `.p3d` files' Shader and PrimGroup chunks in
`build/rcf/`):

| program | instr. | paired | inputs | outputs | constants read (before the epilogue) | relative | selected by | constants from | data needs it |
|---|---|---|---|---|---|---|---|---|---|
| `skin` | 68 | 8 | v0-2, v9-12, v15 | oPos oD0 oD1 oFog.x oT0 oT1 oT2 oT3 | c96, c98-105 | c113-115 | FUN_00327860 (prim buffer stream): vertex flags bit 7 and bit 8 | FUN_00324270; bones d3dExtHardwareSkinning::vfunc_5 | yes: all 387 skinned prim groups (format 0x2191) |
| `skin_onebone` | 43 | 7 | v0, v2, v9-12, v15 | oPos oD0 oD1 oFog.x oT0 oT1 oT2 oT3 | c96, c98-112 | c113-115 | FUN_00327860: bit 7 without bit 8 | FUN_00324270; bones d3dExtHardwareSkinning::vfunc_5 | no prim group in the data (every skinned one has weights); keep |
| `point_sprite` | 9 | 2 | v0, v3, v14 | oPos oD0 oPts.x | c98-101 | - | nothing (d3dPointSpriteShader slot 23 returns "") | d3dPointSpriteShader | no |
| `toon2` | 29 | 5 | v0, v2, v9 | oPos oD0 oFog.x oT0 oT1.x oT2.x | c97-104, c106-110, c112-115 | - | d3dToon2VertexShader slots 4/23 | d3dToon2VertexShader | no (class unused) |
| `toon` | 21 | 4 | v0, v2, v9 | oPos oD0 oFog.x oT0 oT1.x | c98-104, c106-111, c119 | - | d3dToonVertexShader slot 23 | d3dToonVertexShader | no (class unused) |
| `skin_toon` | 45 | 5 | v0-2, v9, v15 | oPos oD0 oFog.x oT0 oT1.x | c96, c98-101, c105, c107, c109, c188-190 | c113-115 | d3dToonVertexShader slot 23 (skinned) | d3dToonVertexShader | no (class unused) |
| `refract` | 54 | 6 | v0, v2, v9 | oPos oD0 oD1 oFog.x oT0 oT1 | c96, c98-104, c107, c109-118, c121 | - | d3dRefractVertexShader slots 4/23 | d3dRefractVertexShader | yes: 43 prim groups |
| `skin_refract` | 72 | 8 | v0-2, v9, v15 | oPos oD0 oD1 oFog.x oT0 oT1 | c96, c98-101, c103-105, c188-191 | c113-115 | d3dRefractVertexShader slot 23 (flag +0x7d) | d3dRefractVertexShader | only if refract meets a skinned mesh at run time; keep |
| `spheremap` | 58 | 9 | v0, v2, v9 | oPos oD0 oD1 oFog.x oT0 oT1 | c96-104, c110-121, c123-125 | - | d3dSpheremapVertexShader slots 4/23 | d3dSpheremapVertexShader | no (class unused) |
| `environmap` | 48 | 7 | v0, v2-3, v9 | oPos oD0 oD1 oFog.x oT0 oT1 | c96, c98-101, c110-121, c123 | - | nothing (registered only) | - | no |
| `bumpmap` | 22 | 8 | v0, v2, v6, v9-10, v15 | oPos oFog.x oT0 oT1 oT2 oT3 | c96, c98-101, c117, c119-120 | - | d3dBumpMapVertexShader slots 4/23 | d3dBumpMapVertexShader | no (class unused) |
| `simple_multicbv` | 34 | 6 | v0, v3-4, v9 | oPos oD0 oFog.x oT0 | c96, c99, c106-108, c110-113, c126-137 | - | d3dSimpleShader slot 23 (param MCBV) | d3dSimpleShader::vfunc_24, FUN_0032a5a0 | unlikely: MCBV = 0 in all data |
| `simple_proximity` | 30 | 7 | v0, v3, v9 | oPos oD0 oFog.x oT0 | c96, c106-108, c110-113, c126-137 | - | d3dSimpleShader slot 23 (param CBVP) | d3dSimpleShader::vfunc_24, FUN_0032a5a0, FUN_0032a600 | unlikely: CBVP = 0 in all data |
| `layered_multicbv` | 34 | 7 | v0, v3-4, v9-10 | oPos oD0 oFog.x oT0 oT1 | c96, c99, c106-108, c110-113, c126-137 | - | d3dLayeredShader / d3dLightMapShader slot 23 (MCBV) | d3dLayeredShader | unlikely: MCBV = 0 in all data |
| `layered_proximity` | 30 | 8 | v0, v3, v9-10 | oPos oD0 oFog.x oT0 oT1 | c96, c106-108, c110-113, c126-137 | - | d3dLayeredShader / d3dLightMapShader slot 23 (CBVP) | d3dLayeredShader | unlikely: CBVP = 0 in all data |
| `layered_lightmap_multicbv` | 34 | 8 | v0, v3-4, v9-11 | oPos oD0 oFog.x oT0 oT1 oT2 | c96, c99, c106-108, c110-113, c126-137 | - | d3dLayeredLMapShader slot 23 | d3dLayeredLMapShader | no (class unused) |
| `layered_lightmap_proximity` | 30 | 9 | v0, v3, v9-11 | oPos oD0 oFog.x oT0 oT1 oT2 | c96, c106-108, c110-113, c126-137 | - | d3dLayeredLMapShader slot 23 | d3dLayeredLMapShader | no (class unused) |

17 programs, 661 instructions; every one ends with the screen-space epilogue (c58/c59): True
operations: mul 142, dp3 134, dp4 128, mov 94, add 78, mad 70, max 28, rcp 28, rsq 20, rcc 17, min 16, arl 10, lit 6, sge 4

How the program is chosen: a shader class's slot 23 returns a program name (`""` for fixed function), and
`FUN_00327860` (the prim buffer stream) passes it to the registry lookup (`FUN_00321da0`), using `skin` /
`skin_onebone` when the shader gives none and the prim buffer's vertex flags have bit 7 (skinned) set; bit 8
(several bones per vertex) picks `skin`. Evidence for the last column:

- **Skinned meshes all use `skin`.** All 387 skinned PrimGroups (on `simple` shaders) have both a matrix list and a
  weight list (vertex format 0x2191: bits 7 and 8 set). No PrimGroup has format 0x2091, which would select
  `skin_onebone`, assuming the flags word FUN_00327860 receives is the PrimGroup's vertex format (to confirm).
- **`refract`**: 43 PrimGroups use the `refract` shader, none skinned, so `skin_refract` needs a run-time case
  (the class sets its flag at +0x7d).
- **The `*_multicbv` / `*_proximity` programs are probably never selected.** `d3dSimpleShader` and
  `d3dLayeredShader` choose them from two parameters whose names say what they are, `MCBV` (multiple
  colour-by-vertex sets) and `CBVP` (colour-by-vertex proximity). They are **0 in all 7,196 `simple` and `layered`
  Shader chunks that carry them** (the other 76 of the 7,272 do not set them), and the only game code that sets them at run time (`FUN_002821d0`, the
  `CLightQueue` constructor) sets them to 0. No script or other data file names them. (The 4CC-to-flag binding
  is filled at start-up, so "MCBV sets +0x84, CBVP sets +0x8c" is by name and order, not yet by a run-time check.)
- **Unused classes**: `toon`, `toon2`, `spheremap`, `bumpmap`, `layeredlmap`, `pointsprite` appear in no data
  ([graphics-backend.md](graphics-backend.md#what-the-data-actually-uses)); `environmap` and `point_sprite` are
  selected by nothing at all (`d3dReflShader`, the data's `environment`, uses fixed function).

**So the data needs 2 programs for certain (`skin`, `refract`), 2 more if run-time cases reach them
(`skin_onebone`, `skin_refract`), and probably none of the other 13.** That replaces the plan's "about 10". Before
writing the rest, log the registry lookups (`FUN_00321da0`'s name argument) through a full hybrid replay, as the
plan already proposes for the factory table.

## The pipeline

### `tools/nv2a_vp.py`: decoder, assembler, interpreter

- `parse_blob`, `decode`/`encode` (exact round trip of all 661 game instructions), `disasm` (vs.1.1-style text;
  a pair is written `mac ... + ilu ...`, a temp-and-output write `r3.xy|oT0.xy`), `assemble` (our text back into
  microcode, with the hardware's constraints: one input and one constant per instruction, a paired ILU writes r1
  only, add/mad share operand C with the ILU, one output write), `info` (registers read and written, relative
  bases, uninitialised reads, the epilogue), `census`.
- `run(prog, v, c, position="screen" | "clip")`: one vertex, float32 arithmetic (Python doubles rounded to float32
  after every operation; a double result rounded once is the correctly rounded float32 result for + - x / and
  sqrt). Next to every value runs an **absolute error bound**, the largest distance between this result and the
  result of any other correct float32 evaluation of the same mathematics (see Tolerance). A vertex whose relative
  constant index leaves 0..191, whose `arl` operand is within its bound of an integer, or whose outputs are not
  finite, is reported `bad` and skipped by the comparison.
- No numpy: the venv has none, and one vertex of a 72-instruction program takes about 0.2 ms.

### `tools/shader_equiv.py`: a bgfx shader against a program

Levels, as in equiv.py:

| level | check | fails on |
|---|---|---|
| 1 | the `.sc` compiles with bgfx's shaderc for SPIR-V, Metal, GLSL 430, ESSL 300 and WGSL (`--quick`: SPIR-V only) | `compile_error` |
| 2 | interface: every input register the program reads is fed by a shader input, every output it writes is produced, every uniform maps onto constant registers; warns on constants the program reads that no uniform covers | `interface_error` |
| 3 | differential execution on directed, structured and fuzzed vertices; every output component the program writes is compared | `fail` (first differing output register and vertex), `inconclusive` (fewer than 50 vertices ran, or a written component was never compared), `equivalent` |

**Why execute SPIR-V on the CPU.** shaderc turns the `.sc` into SPIR-V with glslang and runs spirv-opt's
performance passes; the Vulkan binary is that SPIR-V and the Metal and WGSL outputs are cross-compiled from it
(SPIRV-Cross, Tint: `tools/shaderc/shaderc_metal.cpp`, `shaderc_wgsl.cpp`). Interpreting it therefore tests the
program the backends are built from, after the compiler's optimisations, which a reference evaluator of our own
`.sc` text would not (it would test our reading of the source, not what shaderc made of it). It needs no GPU,
window or driver, runs headless on any machine a batch agent uses, and is deterministic. The alternative, drawing
one point per vertex through bgfx's Metal backend into a float target, tests the real GPU arithmetic but needs a
window session, gives answers that vary with the GPU and driver, and is not available on Linux batch machines; it
remains a useful later spot check. The SPIR-V interpreter (about 60 opcodes and the GLSL.std.450 functions bgfx
shaders use) reads opcode names from Khronos's published grammar files in bgfx's bundled SPIRV-Headers.
What it cannot see: the GPU's own arithmetic (fused multiply-adds, fast-math reciprocals) and the GLSL/ESSL
outputs, which come from glslang's GLSL front end and are only compile-checked.

**Annotations** in the `.sc` (comments; shaderc ignores them) tie the shader to the program:

```glsl
// nv2a-program: skin_onebone                      a game program name, or a .vp/.bin path relative to the .sc
// nv2a-input: a_position = v0 position            input kinds: position normal color uv weight index:<stride>:<n> any
// nv2a-input: a_color0 = v3 color bgra            "bgra": a D3DCOLOR the bgfx attribute delivers as B, G, R, A
// nv2a-uniform: u_vc = c96                        u_vc[i] is hardware constant c[96 + i]
// nv2a-output: v_fog = oFog                       only where the default names do not apply
// nv2a-const: c96 = fixed 0 1 256 0.5             what the game puts there (kept in every vertex set)
// nv2a-const: c98..c101 = projection              hints for the structured set: matrix projection bones
//                                                 direction position color "range lo hi"
```

Default outputs: `gl_Position` = oPos (clip space), `v_color0/1` = oD0/oD1, `v_fog` = oFog.x, `v_texcoord0-3` =
oT0-oT3. Each input gets the components the shader's attribute declares and the rest as (0, 0, 0, 1), on both
sides (what a vertex buffer with that declaration gives the NV2A and a bgfx backend).

**Vertex sets** (default 600 + 2 directed; `--inputs`, `--seed`): half *structured* (game-like: affine and
perspective matrices, unit light directions, colours in [0, 1], byte-valued colours and bone indices, positions to
+-100), half *fuzzed* (every input and constant uniform in [-8, 8] with 5% exact 0, +-1, 0.5, except constants the
game sets to literals and index inputs, which stay valid so relative addressing lands in range).

**Report.** Text by default (the first differing output component, its value and expected value with bit
patterns, the allowed difference, the vertex's inputs, how many vertices differ); `--json` gives the full dict
(`status`, `level`, `level1.profiles`, `level2.{issues,warnings,inputs,uniforms,outputs}`, `level3.{vertices_run,
vertices_skipped, skip_reasons, by_kind, components_compared, exact_components, ambiguous, never_compared,
colour_unclamped, max_ratio, mismatches, spirv_ops, tolerance}`). Exit status 0 only for `equivalent`.

### Tolerance

A component passes when |shader - reference| <= 4 x bound + 2^-100, with the bound tracked through the program:

- **Exact where the hardware is exact.** `mov`, swizzles, negation, masks, `min`, `max`, `sge`/`slt` away from the
  threshold and `arl` carry no error: a bound of 0 demands the same float bit for bit (+0 and -0 compare equal).
  Texture coordinate pass-throughs are reported as `bit-exact` components.
- **Arithmetic** (`mul add mad dp3 dp4 dph dst`): the first-order bound |a| eb + |b| ea + ea eb plus one ulp of every
  rounded product and partial sum (2n ulps of the sum of magnitudes for an n-term dot product). This covers a
  fused multiply-add, another association or another order of the terms, and cancellation (the bound is relative
  to the magnitudes summed, not to the result).
- **`rcp rsq rcc`**: the input's bound through the derivative plus 4 ulps. Vulkan, GLSL and WGSL allow 2.5 ulps or
  less for 1/x, division and inversesqrt, and the NV2A's own accuracy is undocumented.
- **`exp`/`log`** (partial precision, "at least 10 bits" in vs.1.1): 2^-10 relative on the approximated component;
  **`lit`'s power**: 2^-8 relative. (The game uses no `exp`/`log`; `lit` 6 times.)
- **Discontinuities** (`sge`/`slt` with operands within their bound of each other, `lit`'s branches likewise, the
  floor in `exp`/`log`): the component's bound becomes infinite and it is not compared on that vertex (counted as
  `ambiguous`); for `arl` and out-of-range relative constants the vertex is skipped. Exact operands are never
  ambiguous, so `u >= 0.5` against an exact 0.5 is checked.
- **Factor 4**: the reference and the shader each carry their own rounding, each within one bound of the exact
  value, so 2 is the minimum; 4 leaves room for GPU-side approximations. Measured headroom: correct but
  differently written shaders (division instead of `rcp` x, other summation orders, matrices built with
  `mtxFromRows` and `mul`, `normalize()`, a loop over lights) use 5% to 14% of the allowance over 3,000 vertices,
  and the wrong variants miss by orders of magnitude.
- **Colour outputs are compared after a [0, 1] clamp** of the reference (Direct3D 8 clamps vertex shader colour
  outputs; a bgfx varying is not clamped, so the shader must `saturate`). `--no-color-clamp` turns it off. The
  report counts how many compared colour components were strictly inside (0, 1), so a test where everything
  saturates is visible.
- **Undefined behaviour is NaN.** SPIR-V leaves `pow(x < 0)`, `pow(0, y <= 0)`, `inversesqrt(x <= 0)`, `log(x <= 0)`,
  `sqrt(x < 0)` and `min`/`max`/`clamp` of a NaN undefined; the interpreter returns NaN for them and records them.
  A shader that lets one reach an output fails (with the undefined operations listed); one whose compiled code
  computes an undefined value only to discard it passes, which matters because spirv-opt turns
  `ndl > 0.0 && ndh > 0.0 ? pow(ndh, p) : 0.0` into a select that evaluates `pow` on every vertex.

## Five proofs

All under [`src/platform/sdl/pddi/shaders/vp/`](../src/platform/sdl/pddi/shaders/vp/) (own `varying.def.sc`: the
vertex-program shaders need normals, blend indices, two colours, fog and four texture sets). 3,000 vertices,
all five profiles:

| shader | program | result | compared | notes |
|---|---|---|---|---|
| `vs_vp_simple_proximity.sc` | `simple_proximity` (30 instr.) | **equivalent**, 1.4 s | 39,026 components on 3,002 vertices; oT0 bit-exact; every colour component inside (0, 1) on about 1,500 vertices | transform, world position, four inverse-square point lights added to the vertex colour (D3DCOLOR swizzle), fog from world z |
| `vs_vp_skin_onebone.sc` | `skin_onebone` (43 instr.) | **equivalent**, 2.1 s | 87,058 components; oT0-oT3 bit-exact; oD1 inside (0, 1) on about 420 vertices | bone from a relative constant index, four directional lights, Blinn specular with the `lit` rule, fog from view z |
| `vs_vp_skin.sc` | `skin` (68 instr.; the one the data needs) | **equivalent**, 3.4 s | 87,058 components on 3,002 vertices; oT0-oT3 and both alphas bit-exact; oD0 inside (0, 1) on about 1,150 vertices, oD1 on about 470 | three-bone blended position (third weight 1 - w0 - w1), normal from bones 0 and 1 only, renormalised (zero normal stays zero), four lights as `skin_onebone`, fog from view z |
| `vs_vp_refract.sc` | `refract` (54 instr.; 43 prim groups) | **equivalent**, about 1 s | 63,042 components on 3,002 vertices; worst 1.6% of the allowance; oFog, oT1 bit-exact; oD0 inside (0, 1) on about 1,150 vertices, oD1 on about 310 | view-dependent factor k from the transformed normal and screen position scales every light term (the program's "n.l" is k times the sum of -direction); oT0 = projected normal times scale plus screen position times viewport; alpha is k |
| `vs_vp_skin_refract.sc` | `skin_refract` (72 instr.; run-time case) | **equivalent**, about 3 s | 63,021 components on 3,001 vertices (1 skipped: a zero normal makes oT0 infinite); oD0 inside (0, 1) on about 1,150 vertices | `skin`'s blend and lighting, `refract`'s oT0 built from the blended normal; alpha is c191.w |

All follow the program's order of operations, so in practice every component is bit-identical (worst 0% of the
allowance). Deliberately wrong variants in `tests/shaders/fixtures/` fail:

- `vs_wrong_simple_proximity.sc` (the D3DCOLOR byte order not undone): `fail` at the first structured vertex,
  `oD0.x = 1, expected 0.540772736`.
- `vs_wrong_skin_onebone.sc` (`lit`'s n.h > 0 test dropped, so a power <= 0 evaluates pow(0, p)): `fail` on the
  fuzzed vertices that reach it (4 of 600 vertices, 12 of 3,000), `oD1.x = nan, expected 0`, with `pow(0.0, -1.67)` listed as
  the undefined operation. The structured set alone (powers 0..16) does not see it: the fuzzed half earns its keep.
- `vs_wrong_skin.sc` (the normal blended by 1 - w1 instead of 1 - w0): `fail` at the first structured vertex.
- `vs_wrong_refract.sc` and `vs_wrong_skin_refract.sc` (oT0's v not flipped): `fail` on `oT0.y` at the first directed/structured vertex.
- `vs_synth_wrong.sc` (`>` for `sge`'s `>=`): fails only on fuzzed vertices whose u is exactly 0.5.

Writing the first proof also caught a slip of ours (a constant offset of 11 instead of 10) at the first
structured vertex.

## How a batch agent writes and proves a shader

1. `tools/nv2a_vp.py info <program>` and `dis <program>` (on the machine; the listing stays in the agent's
   context or `build/`, never in a tracked file). Read the shader class's constant upload in the verified tree
   (`build/tree/src/platform/xbox/pure3d/`, the census's "constants from" column) to name what each register holds.
2. Write `src/platform/sdl/pddi/shaders/vp/vs_vp_<program>.sc`: readable GLSL in bgfx's dialect, one `u_vc`
   array mapped to c96.. (the game's constant uploads all start at c96 or above; c58/c59 belong to the runtime), `#define`s naming the
   registers, comments saying what the program computes and where its constants come from (our words, as in the
   two proofs). Follow the program's order of operations where it costs nothing (bit-identical results make
   reviews trivial) but write it as shader code, not a transliteration of the listing.
3. Annotate inputs (with their kinds), the uniform, the fixed constants the game uploads (`nv2a-const: c96 = fixed
   ...`) and structured hints for the rest.
4. `tools/shader_equiv.py <src> --inputs 3000`. On `fail`, the report names the first output component and the
   vertex; rerun with `--seed` or more inputs after fixing. `interface_error` lists what is not mapped.
   `inconclusive` means some written component was never compared: add structured hints so the vertices reach it.
5. Done when `equivalent` at 3,000 inputs and the report shows the colour components exercised inside (0, 1).
   Record the result in the shader's header comment.

## Plan

**Vertex programs.** Order by need: `skin`, `refract`, `skin_refract` and `skin_onebone` are done (see above); then, only if the hybrid lookup log shows them,
`simple_multicbv`, `layered_multicbv`, `layered_proximity` (`simple_proximity` is done). The other nine are for
classes no data uses. Each is a single batch item with this tool as its acceptance test.

**Wired into the backend (G3, 2026-10-19; [graphics-backend.md](graphics-backend.md) section 9).** `tools/wine_gfx.py
shaders` compiles `shaders/vp/` with its own varying file and embeds the results; a draw's program is the prim
buffer's (FUN_00327860: the name it was created with, else `skin`/`skin_onebone` for skinned vertex flags); the
backend keeps a 192-register constant file and uploads c96..c191 as `u_vc`, exactly the mapping the annotations
state, so the proven shaders run unchanged; the vertex the shaders read is converted from the game's packed layout
(FUN_00326e90 / FUN_003290e0: 11:11:10 normals and weights unpacked, the bone-index bytes reordered so `a_indices.x`
is the NV2A's `v15.x`, D3DCOLORs left as they are for the shaders' own swizzles); Direct3D's [0, w] clip depth is
remapped on the CPU where bgfx wants [-w, w]. `skin` and `skin_onebone` get their constants from the skinning
extension (bones) and FUN_00324270 (material, lights, projection): drawn and checked by the self-test (bones blended,
lit) on Metal and on Vulkan under Wine. `refract`/`skin_refract` get theirs from d3dRefractVertexShader::vfunc_24
(0x32f3b0, ported in G4: [graphics-backend.md](graphics-backend.md) section 12): c98-c101 the transposed
world x view x projection, c102-c105 the transposed world, c107 the viewport, c108 the scale (back buffer / mode
size x REFI), c110-c112 the material, c113-c118 three directional lights, c121.w the intensity less 0.3; skinned,
only c188-c191 after the skinning extension's own. A mesh gets the program through the vertex program extension
(0x106: the prim group loaders' slots 4/2/5, a streamed group's binding through slot 6), and the pixel stage samples
the frame-buffer copy: drawn and checked by the self-test's page 5 on Metal and on Vulkan under Wine.
`simple_proximity` still waits for d3dSimpleShader's upload (unused by the data): drawn with the fixed-function
program, logged once. bgfx only pairs a vertex shader with a fragment shader whose inputs are exactly
its outputs, so the stage fragment shader exists per output set (`fs_vp_stage`, `fs_vp_stage5`, `fs_vp_stage3`).

**Fixed function** (proven in G5). The default path (no program) is D3D8 fixed-function T&L, specified by public
documentation and by the state the game gives it, not by game microcode. Rather than `.vp` programs per variant (the
plan before), `tools/d3d_ff.py` is a reference of the pipeline in Python (transform, normals by the inverse transpose
of the world-view matrix, directional and point lights with range and attenuation, Blinn specular with a local
viewer, texture coordinate generation (uv sets, camera-space normal / position / reflection vector) and the texture
transform with Direct3D's (u, v, 1, 0) rule for 2D coordinates, fog depth) configured as the verified sources set it
up: FUN_00320c60 (COLORVERTEX on, every material source D3DMCS_MATERIAL: a lit draw ignores the vertex colour),
FUN_00329f70 (LIGHTING, SPECULARENABLE when the power is above 0, the material), FUN_00321310 (Specular = Diffuse,
Ambient = 0 for every light), LOCALVIEWER / NORMALIZENORMALS at Direct3D's defaults (on / off: the game never sets
them). It drives `vs_vp_ff.sc`'s SPIR-V through `shader_equiv.py`'s machine with the constants laid out as
`bgfx_draw.cpp` ffConstants does (a mirror in `constants()`), 300 random states x 10 vertices per configuration.
Configurations, from what the data's shader classes set up: unlit (one or two uv sets), lit with 1-4 directional
lights, lit + specular with point and directional lights, a uniformly and a non-uniformly scaled modelview,
layeredReflect's three stages (the reflection vector through the sphere map), environment's two, and the generators
no data uses. Tolerance: colours 2^-14 absolute; positions, fog and coordinates 2^-16 times the sum of the magnitudes
that make them; vertices with N.L or N.H within 1e-4 of 0 or a point light within 0.1% of its range are not compared
(counted as ambiguous: 0-8 of 3,000). **All 10 configurations equivalent at 3,000 vertices, worst 5% of the
tolerance.** Writing it found three differences from the game's state in G3's shader, now fixed: the vertex colour
used as the lit material, normals by the modelview and renormalised, directional light directions not normalised.
Broken fixture: `vs_wrong_ff.sc` (no linear attenuation term) fails exactly the four configurations with point
lights. `vs_vp_ff2s.sc` (two-sided lighting, G5) is proven the same way, its back colours against the reference on
the reversed normal. Assumptions (our reading where the documentation is silent): a light adds nothing where
N.L <= 0, no specular where N.H <= 0.

**Pixel side.** Two parts, both without vendor material:

- *Combiner states* (**done in G2**, [graphics-backend.md](graphics-backend.md) section 10). The texture-stage state
  the shaders set is D3D8 texture-stage operations, defined in public documentation. Each data-used shader class's
  pass set-up is ported onto a model of the D3D device state (`bgfx_combiner.cpp`); the draw makes a canonical key
  of the active stages, and each of the 100 keys the classes can produce (`shaders/vp/combiners.txt`, listed by
  running the classes) has a generated fragment program (`fs_cmb_<hash>`: `fs_vp_stage.sh` with the stages as
  constants); `fs_vp_stage{,5,3}.sc` are the same combiner with the stages as uniforms, for other keys and for the
  vertex programs with fewer outputs. Checked on the GPU rather than by an `fs` mode of this tool: the self-test's
  sweep page draws every key through both programs, colour and alpha, against a CPU reference of the operations
  (written separately from the shader) on Metal and on Vulkan under Wine. **G5: `tools/d3d_combiner.py`** proves
  every key's generated program and the generic one on fuzzed interpolants, texels, texture factor, alpha test,
  specular add, fog and coordinate scale/offset (600 pixels a program; all profiles compile): 200 of 200
  equivalent, max difference 4e-7 (tolerance 2^-16); `fixtures/fs_wrong_vp_stage.sh` (op 20 without the inverse
  alpha) fails exactly the 12 keys that use op 20, through both programs. The reference is a third implementation
  (Python, from the documentation), separate from the shader and from the self-test's C++ one.
  `vs_vp_ff.sc` now also generates each stage's texture coordinates (a uv set, or the camera-space normal,
  position or reflection vector) and applies D3DTS_TEXTUREn under D3DTTFF, which a `.vp` proof of it would have to
  cover too.
- *The 17 `xps.1.1` effect shaders* (`d3dExtFramebufferEffects` set-up FUN_00320540: 7 colour-pass levels x 2
  sides + the threshold program at 0x432da0; the two never-filled slots 14/15 are unreachable) and the five
  `ps.1.1` programs FUN_00320330 assembles through `FUN_003202b0` (its only caller: the gaussian's 1-4 tap sums and
  the bloom's composite). **Translated in G4** ([graphics-backend.md](graphics-backend.md) section 12):
  `shaders/fx/fs_fx_filter.sc` is the colour-pass family as one program (the level's co-issued alpha multipliers
  and adds as uniforms, the register combiners' [-1, 1] clamps, 8-bit constants quantised on the CPU) plus the
  threshold; `fs_fx_blur.sc` the sums and the composite. Checked on the GPU against a CPU reference written from the
  instruction text in `selftest_scene.cpp` (pages 6 and 7; a missing doubling in one level's add chain fails 8 of
  13 probes). **Proven in G5** against `tools/xps.py`, an interpreter of ours for the game's program text (below).
  Still open: the NV2A combiners' internal precision (9-bit signed) and the rounding of `def` constants, which both
  the translation and the interpreter take as float (application constants are 8-bit in both).

### Pixel shaders: the framebuffer effects (`tools/xps.py`, G5)

The programs are the game's own text: the five `ps.1.1` sums FUN_00320330 hands to FUN_003202b0 (in our verified
source), the 14 colour-pass programs FUN_00320540 assembles from fixed pieces (rebuilt by the same rules,
`filter_program`), and the threshold program whose text FUN_00320540 copies from 0x432da0 (read from the player's
XBE at run time; not stored). `xps.py` parses them and runs them with the semantics of Microsoft's public `ps.1.1`
documentation and the NV2A register combiners' documented range: registers are 4-vectors, `t<n>` from stage n at
coordinate set n, application constants quantised to 8 bits in [0, 1], `def` constants as written; source modifiers
`-`, `_bx2`, `_bias`, `1-` and the `.a`/`.b` selectors; `mov add sub mul mad lrp dp3 dp4 cnd` (dp3/dp4 replicate
into every written component, so `r0.a` holds the dot product; `cnd` is `r0.a > 0.5`); `_x2 _x4 _d2` then every
result clamped to [-1, 1] (`_sat`: [0, 1]); `+` co-issues with the instruction before (both read the registers as
they were); the output is r0 clamped to [0, 1]. `_bx2`/`_bias` of a value outside [0, 1] is reported (undefined in
ps.1.1; it never happens with these programs).

`xps.py prove` runs each program and the bgfx translation that draws it (`fs_fx_filter.sc` with the u_fxProg/u_fxK
that `bgfx_effects.cpp` sets for that level and side, read from the C++ through `pddi_smoke --fx-params`;
`fs_fx_blur.sc` for the sums and the composite) on 6 directed and 3,000 random pixels (8-bit texels, 10% exactly 0
or 1; constants uniform in [0, 1] with 10% exactly 0, 0.5 or 1, quantised the same for both). Tolerance: 2^-16
absolute per output component (1/257 of an 8-bit step; float32 rounding through at most 14 instructions with x4/x2
scaling is below 4e-6); a pixel whose `cnd` operand is within 2^-12 of 0.5 is not compared (none were). **All 20
equivalent**, max difference 4e-6; most pixels hit at least one clamp (2,629-2,998 of 3,006 for the colour pass),
and 2,224-10,990 output components per program lie strictly inside (0, 1). Broken fixtures (`tests/shaders/
fixtures/fx/`): the colour pass without the clamp after `mul_x2` fails the eight programs of levels 1-8 (at 16 and
above the result saturates either way); the four-tap sum reading its fourth texture at the third set's coordinates
fails `blur4` and nothing else. `tests/shaders/test_xps.py`: hand-computed interpreter cases (8-bit constants, the
clamp, co-issue, dp3 into alpha, `cnd`'s strict test) and the proofs.

## Open questions

- Which programs run: log `FUN_00321da0`'s name argument (and the prim buffer flags) through a full hybrid
  replay. The census's conclusions for `skin_onebone`, `skin_refract` and the four `*_multicbv`/`*_proximity`
  programs rest on the data scan and on the MCBV/CBVP binding by name.
- Whether the flags word FUN_00327860 receives is the PrimGroup's vertex format.
- The NV2A's accuracy for `rcp`/`rsq`/`rcc`/`lit`, `0 x inf`, an `arl` bias, the exact `rcc` limits (none matters
  for the game's inputs as far as we can see; a hybrid-build capture of real vertex outputs would settle it).
- Whether D3D8's colour-output clamp holds on the NV2A for oD0/oD1 exactly as `saturate` (the comparison
  assumes so).
- A GPU spot check (bgfx Metal, one point per vertex into an RGBA32F target) to bound the real backends' error
  against the SPIR-V interpreter.
- The Xbox's NORMALIZENORMALS default (the fixed-function proof takes Direct3D's documented off; `u_vc[13].w`
  turns renormalisation on if a hybrid capture of a scaled lit mesh shows it).
- What the NV2A computes for a vertex program that writes no oB0/oB1 under two-sided lighting (so `refract` keeps
  its front colours on back faces).
