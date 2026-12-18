# Vulkan regression tests

From the repository root on Windows with MSVC and CMake:

```powershell
cmake -S Tools/VulkanTests -B build/vulkan-texture-tests -A x64
cmake --build build/vulkan-texture-tests --config Release
ctest --test-dir build/vulkan-texture-tests -C Release --output-on-failure
```

The registry test needs no Vulkan driver or client data. It tracks 40,000 synthetic image
handles, crosses the former 16,384-image limit, checks allocation failure rollback, and
verifies lookup, metadata, deletion, wrapped probe chains, and reinitialization.

Pass `-DVULKAN_TEXTURE_DEVICE_TEST=ON` when configuring to also run a driver test.
It opens a hidden window, creates 20,000 simultaneous one-pixel images, releases and
replaces alternating images, then checks that all 30,000 allocations were destroyed.
It requires a Vulkan-capable GPU and driver but no client data or server connection.

`-DVULKAN_PRESENT_DEVICE_TEST=ON` also builds `presentation_device`. It uses the
engine's actual dynamic Vulkan loader, device selection, Win32 surface and
swapchain. It acquires, clears, submits and presents eight alternating red/blue
frames, resizes the window, rebuilds the swapchain and presents another eight.
Every returning Vulkan operation, completion fence, present result and changed
extent is checked. Renderer/validation callback errors fail the fixture, including
teardown errors. It reports whether the validation layer and callback were actually
enabled; absence is not called a validation-layer pass. No game data or shader compilation is needed; a render-pass
clear supplies the image contents.

It then initializes the engine memory/texture/frame/present modules, clears the
real scene target red and blue with a green rectangle inside each render pass,
and checks every BGRA channel in two 4x4 CPU readbacks. Two additional frames go
through the engine's actual embedded presentation shaders. The fixture checks
submitted/presented counters, readback completion and complete texture cleanup.
This phase emits its own exact marker for separate harness qualification.

The fixture establishes clear/submit/present, resize and engine scene readback
behavior. Readbacks precede the presentation shader; they do not read compositor
pixels, run data-derived game shaders or measure performance. Software
Lavapipe execution under Linux ARM64 Wine is separate from Windows GPU execution
and Android/Adreno qualification. `texture_device` only initializes a swapchain
and checks resource allocation; it submits no frames and cannot establish
presentation by itself. Both device fixtures fail when no suitable runtime or
driver is available, rather than skipping and reporting a pass.

Build Windows ARM64 fixtures with the hosted runner's generator:

```powershell
cmake -S Tools/VulkanTests -B build/vulkan -G "Visual Studio 18 2026" -A ARM64 `
  -DVULKAN_TEXTURE_DEVICE_TEST=ON -DVULKAN_PRESENT_DEVICE_TEST=ON
cmake --build build/vulkan --config Release --parallel 4
```

The Windows CI matrix builds the two device binaries and runs the driver-free
registry test. Hosted Windows images are not assumed to provide Vulkan hardware;
the device fixtures are retained for explicit runtime execution.

## Rigid M2 hardware instancing

Set `VULKAN_RIGID_SHADERS` to a directory containing the Retail manifest and its
translated SPIR-V. For example, from a shell with `WOW_CLIENT` set to the client directory,

```powershell
cmake -S Tools/VulkanTests -B build/rigid -A x64 "-DVULKAN_RIGID_SHADERS=$env:WOW_CLIENT/VulkanShadersRetail"
cmake --build build/rigid --config Release
ctest --test-dir build/rigid -C Release -V
```

The hidden-window test draws synthetic triangles with Color_T1:11 and Combiners_Add.
It compares the packed and instanced color buffers byte for byte, checks coverage at
2, 11 and 64 placements, verifies counters and exercises rejected input followed by
valid draws. It bypasses M2 scene selection and does not benchmark gameplay.

The Vulkan instancing switch requests grouping even when `M2BatchDoodads` is off.
It leaves the saved preference alone. For a packed versus instanced comparison,
leave `M2BatchDoodads` enabled in both runs. Start in Vulkan and use
`/console M2RigidInstancing 1` to enable hardware instancing for compatible batches.
Use `/console M2RigidInstancing 0` to restore the default packed path. Hold camera,
detail distance and farclip fixed. After each change discard the first 10-second
window, then compare several complete windows in Logs/WorldPerf.log and Logs/vulkan.log.
Check rigid instances and draws per frame, skips, model time and frame time.
The Vulkan log confirms the active switch at startup and after changes. While enabled,
it counts opaque sections, batch-compatible sections, grouped sections, rigid candidates
and fallbacks per frame. Zero rigid instances means the scene did not exercise the path. Inspect repeated
props, outlines, lighting and transitions during movement. Restart between runs
when comparing memory use because previously expanded mesh buffers can stay resident.

## Pooled submission comparison

Run the Release fixture on an idle GPU. Pass the shader directory from the same
client installation used for the other Vulkan device tests.

```powershell
python Tools/VulkanTests/submission_bench.py build/codex-rigid-test/Release/rigid_device.exe <shader-directory> --runs 5 --output build/submit.json
```

Each run starts a fresh process in an isolated temporary working directory.
Each workload compares the original path with verified pipeline reuse, pooled
vertex rebasing and finer palette version tracking in ABBA order. Both paths
use the same executable and device. The baseline retains the new code's
dispatch checks and stamp sizes. Each trial times CPU recording and drain
for 8,807 indexed draws, including a mid-pass clear. GPU readback checks the
final eleven placements outside the timed section. The grouped case moves
the vertex binding every eight draws. Pooled changes it every draw. Changing
also alternates depth writes, changes a matrix and writes unique uniforms.
The first quartet per process and workload is excluded. The table prints
independent medians, the median within-quartet percentage saved and positive
quartet counts. These samples cover submission only. They exclude game
simulation, scene visibility, animation and presentation.
