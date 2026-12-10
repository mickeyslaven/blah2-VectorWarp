#!/usr/bin/env python3
"""Static GPU heap placement, atomic contention, and Vulkan transport contract.

Instant (<1s) fail-closed guard protecting against regressions that silently
place hot GPU compute buffers into HOST_VISIBLE PCIe memory, reintroduce
unbounded CAS float-add loops in resident shaders, disable portable tiled
gather, or disable discrete-GPU coherent-reduction staging.
"""
from __future__ import annotations

from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[2]

DEVICE_LOCAL = "VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT"
HOST_VISIBLE = "VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT"


def strip_comments(source: str) -> str:
    """Remove C/C++ line and block comments while keeping raw GLSL intact."""
    out: list[str] = []
    i = 0
    n = len(source)
    while i < n:
        if source.startswith('R"glsl(', i):
            end = source.find(')glsl"', i + 7)
            if end == -1:
                out.append(source[i:])
                break
            out.append(source[i:end + 6])
            i = end + 6
        elif source[i] == '"':
            j = i + 1
            while j < n:
                if source[j] == '\\':
                    j += 2
                    continue
                if source[j] == '"':
                    j += 1
                    break
                j += 1
            out.append(source[i:j])
            i = j
        elif source.startswith("//", i):
            nl = source.find("\n", i)
            if nl == -1:
                break
            out.append("\n")
            i = nl + 1
        elif source.startswith("/*", i):
            end = source.find("*/", i + 2)
            if end == -1:
                break
            out.append("\n" * source[i:end + 2].count("\n"))
            i = end + 2
        else:
            out.append(source[i])
            i += 1
    return "".join(out)


def extract_glsl_blocks(source: str) -> list[str]:
    return re.findall(r'R"glsl\((.*?)\)glsl"', source, flags=re.DOTALL)


def find_unbounded_cas_float_loops(source: str) -> list[str]:
    """Detect CAS float-add loops (e.g. accumulateEnergy) in shader source."""
    findings: list[str] = []
    if re.search(r"\baccumulateEnergy\b", source):
        findings.append("forbidden accumulateEnergy CAS helper found")
    for idx, block in enumerate(extract_glsl_blocks(source)):
        if "atomicCompSwap" not in block:
            continue
        # Any while/do/for loop enclosing atomicCompSwap or floatBitsToUint CAS.
        if re.search(
            r"\b(?:while|do|for)\b[^{;]*\{[^{}]*\batomicCompSwap\b",
            block,
            flags=re.DOTALL,
        ):
            findings.append(f"GLSL block #{idx} contains atomicCompSwap inside a loop")
        if re.search(
            r"\batomicCompSwap\s*\([^;]*(?:floatBitsToUint|uintBitsToFloat)",
            block,
        ):
            findings.append(f"GLSL block #{idx} performs float-bit CAS via atomicCompSwap")
        # Every atomicCompSwap in resident frame shaders must be a one-shot
        # sticky status/error latch (comparing against 0u).
        for match in re.finditer(r"\batomicCompSwap\s*\(([^;)]+)\)", block):
            args = [arg.strip() for arg in match.group(1).split(",")]
            if len(args) != 3 or args[1] != "0u":
                findings.append(
                    f"GLSL block #{idx} has non-sticky atomicCompSwap({match.group(1).strip()})"
                )
    return findings


def _statement_for_assignment(code: str, target: str) -> list[str]:
    """Return full statements assigning to `target = ...;` (handles multiline)."""
    pattern = re.compile(
        rf"(?<![\w.]){re.escape(target)}\s*=\s*([^;]+);",
        flags=re.DOTALL,
    )
    return [match.group(1).strip() for match in pattern.finditer(code)]


def assert_buffer_allocations_device_local(
    code: str,
    target: str,
    device_tokens: tuple[str, ...] = (DEVICE_LOCAL,),
    host_only_tokens: tuple[str, ...] = (HOST_VISIBLE,),
) -> list[str]:
    """Verify every Buffer allocation assigned to `target` requests DEVICE_LOCAL."""
    statements = _statement_for_assignment(code, target)
    allocs = [
        stmt for stmt in statements
        if any(marker in stmt for marker in ("make_unique<Buffer>", "make_shared<Buffer>", "getBuffer(", "reuseOrAlloc(", "buffer("))
    ]
    errors: list[str] = []
    if not allocs:
        errors.append(f"no Buffer allocation found for {target}")
        return errors
    for stmt in allocs:
        if "buffer(" in stmt and "make_unique<Buffer>" not in stmt and "make_shared<Buffer>" not in stmt:
            continue
        has_device = any(tok in stmt for tok in device_tokens)
        if not has_device:
            errors.append(f"{target} allocated without DEVICE_LOCAL: {stmt[:160]}")
        elif any(tok in stmt for tok in host_only_tokens):
            # HOST_VISIBLE is only allowed when explicitly OR'd with DEVICE_LOCAL
            # (unified-memory direct path), never as a raw HOST_VISIBLE branch.
            if not re.search(
                r"(?:host\s*\|\s*device|device\s*\|\s*host|directFlags|"
                r"VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT\s*\|\s*VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT|"
                r"VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT\s*\|\s*VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)",
                stmt,
            ):
                errors.append(f"{target} mixes raw HOST_VISIBLE branch: {stmt[:160]}")
    return errors


def check_resident_frame_contract(source: str) -> list[str]:
    code = strip_comments(source)
    errors = find_unbounded_cas_float_loops(source)
    # Positive check for two-pass workgroup energy reduction.
    for marker in ("writeEnergyPartial", "energyReduceSource", "energyPartials"):
        if marker not in source:
            errors.append(f"missing two-pass energy reduction marker: {marker}")
    # Diagnostic readiness/reference markers relied upon by Layer 2 perf gate.
    for marker in ("status_device_local=", "gpu_ref_cast_ms=", "gpu_ref_pack_ms="):
        if marker not in source:
            errors.append(f"missing resident perf diagnostic marker: {marker}")
    # Hot compute buffers in GpuResidentFrame must allocate DEVICE_LOCAL.
    for target in (
        "status",
        "energyPartials",
        "fused",
        "selectedComplex",
        "replayRaw",
        "replayReference",
        "replayBank",
        "fusionWeights",
        "refinementWeights",
        "finalControls_",
        "item.reference",
        "item.surveillance",
        "item.doppler",
        "reference_",
        "surveillance_",
        "doppler_",
        "transientScratch",
        "deviceCanonical",
    ):
        errors.extend(
            assert_buffer_allocations_device_local(
                code, target, device_tokens=(DEVICE_LOCAL, "device"), host_only_tokens=(HOST_VISIBLE, "host")
            )
        )
    return errors


def check_native_refinement_contract(source: str) -> list[str]:
    code = strip_comments(source)
    errors: list[str] = []
    # The shared buffer() lambda must allocate strictly DEVICE_LOCAL.
    if not re.search(
        r"auto\s+buffer\s*=\s*\[[^\]]*\]\s*\([^)]*\)\s*\{[^}]*make_unique<Buffer>\s*\(\s*context\s*,\s*bytes\s*,\s*VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT\s*\)",
        code,
        flags=re.DOTALL,
    ):
        errors.append("GpuNativeRefinement buffer() helper must allocate VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT")
    for target in (
        "status_",
        "cache_",
        "work_",
        "autoScratch_",
        "autoTwiddle_",
        "suffix_",
        "firstCircSpec_",
        "lower_",
        "solution_",
        "initial_",
        "weights_",
        "autoCorr64_",
        "autoSpec_",
        "corr64_",
    ):
        if not re.search(rf"\b{re.escape(target)}\s*=\s*buffer\s*\(", code):
            errors.append(f"GpuNativeRefinement {target} must allocate via DEVICE_LOCAL buffer() helper")
    return errors


def check_postprocess_contract(source: str) -> list[str]:
    code = strip_comments(source)
    errors: list[str] = []
    for target in (
        "metadata_",
        "integration_",
        "integration32_",
        "currentPower_",
        "angleHistory_",
        "tbdBanks_",
        "replayStatistics_",
    ):
        errors.extend(assert_buffer_allocations_device_local(code, target))
    return errors


def check_tracker_contract(source: str) -> list[str]:
    code = strip_comments(source)
    errors: list[str] = []
    for target in (
        "banks_[0]",
        "banks_[1]",
        "metadata_",
        "clutterPersistence_",
        "canonicalState_",
    ):
        errors.extend(assert_buffer_allocations_device_local(code, target))
    return errors


def check_reference_spectrum_contract(source: str) -> list[str]:
    code = strip_comments(source)
    errors: list[str] = []
    for target in ("metadata_", "phases_", "output_"):
        errors.extend(assert_buffer_allocations_device_local(code, target))
    return errors


def check_wideband_stage_contract(source: str) -> list[str]:
    code = strip_comments(source)
    errors: list[str] = []
    if not re.search(r"device\s*=\s*VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT\b", code):
        errors.append("GpuWidebandStage missing device = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT alias")
    for target in (
        "forward_",
        "ffForwardB_",
        "ffWorkA_",
        "ffWorkB_",
        "ffTwiddles_",
        "ffBases_",
        "work_",
        "spectra_",
        "dispatch_",
        "turns_",
        "deviceHistory_",
        "output_",
    ):
        errors.extend(
            assert_buffer_allocations_device_local(
                code,
                target,
                device_tokens=(DEVICE_LOCAL, "device"),
                host_only_tokens=(HOST_VISIBLE, "host"),
            )
        )
    return errors


def check_atsc_remod_contract(source: str) -> list[str]:
    code = strip_comments(source)
    errors: list[str] = []
    if not re.search(r"devLocal\s*=\s*VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT\b", code):
        errors.append("GpuAtscRemod missing devLocal = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT alias")
    for target in (
        "state_",
        "ambigOwned_",
        "clutterOwned_",
        "rawF32_",
        "r2x_",
        "zBuf_",
        "fftA_",
        "fftB_",
        "zSpec_",
        "hBank_",
        "yEq_",
        "aClean_",
        "kaiserLut_",
        "hRrc8k_",
        "pn511Fft_",
        "tables16k_",
        "knownSync_",
        "rmsPartials_",
        "pilotBuf_",
        "kaiserParams_",
        "winExtract_",
        "pn511Peaks_",
        "ibdfeAux_",
        "daCorr_",
        "z3Packed_",
        "merPartials_",
        "alignBlocks_",
    ):
        errors.extend(
            assert_buffer_allocations_device_local(
                code,
                target,
                device_tokens=(DEVICE_LOCAL, "devLocal"),
                host_only_tokens=(HOST_VISIBLE, "hostVis"),
            )
        )
    # Compute kernels must never bind *Host_ staging SSBOs directly.
    for match in re.finditer(r"mkKernel\s*\([^;]+;", code, flags=re.DOTALL):
        if re.search(r"\b\w+Host_\b", match.group(0)):
            errors.append(f"GpuAtscRemod compute kernel binds Host staging buffer: {match.group(0)[:140]}")
    return errors


def check_portable_vulkan_backend_contract(source: str) -> list[str]:
    code = strip_comments(source)
    errors: list[str] = []
    if "gatherTiled ? gatherTiledSource : gatherSource" not in code:
        errors.append("portable VulkanBackend must bind gatherTiledSource when supported")
    if "limits.maxComputeSharedMemorySize >= 4096u" not in code:
        errors.append("portable VulkanBackend must guard gatherTiledSource with shared memory limit check")
    for target in ("reference_", "surveillance_", "estimate_", "filterReference_", "weights_", "filtered_", "doppler_"):
        errors.extend(
            assert_buffer_allocations_device_local(
                code,
                target,
                device_tokens=(DEVICE_LOCAL, "device", "directFlags"),
                host_only_tokens=(HOST_VISIBLE, "host"),
            )
        )
    return errors


def _extract_function_body(code: str, fn: str) -> str | None:
    """Return balanced `{ ... }` body of a C++ function definition."""
    match = re.search(rf"\b{re.escape(fn)}\s*\([^)]*\)[^{{;]*\{{", code)
    if not match:
        return None
    depth = 1
    start = match.end()
    i = start
    n = len(code)
    while i < n and depth > 0:
        if code[i] == "{":
            depth += 1
        elif code[i] == "}":
            depth -= 1
            if depth == 0:
                return code[start:i]
        i += 1
    return None


def check_coherent_reduction_contract(source: str) -> list[str]:
    code = strip_comments(source)
    errors: list[str] = []
    for fn in ("requestProjectionStaging", "requestInputStaging"):
        body = _extract_function_body(code, fn)
        if body is None:
            errors.append(f"CoherentReductionVulkan missing {fn}")
            continue
        if "VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU" not in body:
            errors.append(
                f"CoherentReductionVulkan::{fn} must auto-enable staging on VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU"
            )
    for target in ("deviceMetadata_", "deviceSamples_"):
        errors.extend(assert_buffer_allocations_device_local(code, target))
    if not re.search(
        r"local\s*=\s*std::make_unique<Buffer>\s*\(\s*context_\s*,\s*host\[role\]->bytes\s*,\s*VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT\s*\)",
        code,
    ):
        errors.append("CoherentReductionVulkan projection mirrors must allocate VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT")
    return errors


class GpuHeapPlacementContractTest(unittest.TestCase):
    def test_gpu_resident_frame_heap_and_atomic_contract(self):
        source = (ROOT / "core/GpuResidentFrame.private.h").read_text(encoding="utf-8")
        self.assertEqual(check_resident_frame_contract(source), [])

    def test_gpu_native_refinement_heap_contract(self):
        source = (ROOT / "core/GpuNativeRefinement.private.h").read_text(encoding="utf-8")
        self.assertEqual(check_native_refinement_contract(source), [])

    def test_gpu_postprocess_heap_contract(self):
        source = (ROOT / "core/GpuPostprocess.private.h").read_text(encoding="utf-8")
        self.assertEqual(check_postprocess_contract(source), [])

    def test_gpu_tracker_heap_contract(self):
        source = (ROOT / "core/GpuTracker.private.h").read_text(encoding="utf-8")
        self.assertEqual(check_tracker_contract(source), [])

    def test_gpu_reference_spectrum_heap_contract(self):
        source = (ROOT / "core/GpuReferenceSpectrum.private.h").read_text(encoding="utf-8")
        self.assertEqual(check_reference_spectrum_contract(source), [])

    def test_gpu_wideband_stage_heap_contract(self):
        source = (ROOT / "core/GpuWidebandStage.private.h").read_text(encoding="utf-8")
        self.assertEqual(check_wideband_stage_contract(source), [])

    def test_gpu_atsc_remod_heap_contract(self):
        source = (ROOT / "core/GpuAtscRemod.private.h").read_text(encoding="utf-8")
        self.assertEqual(check_atsc_remod_contract(source), [])

    def test_portable_vulkan_backend_tiled_gather_and_heap_contract(self):
        source = (ROOT / "src/process/ambiguity/VulkanBackend.cpp").read_text(encoding="utf-8")
        self.assertEqual(check_portable_vulkan_backend_contract(source), [])

    def test_coherent_reduction_vulkan_discrete_auto_staging_contract(self):
        source = (ROOT / "src/process/integration/CoherentReductionVulkan.private.h").read_text(encoding="utf-8")
        self.assertEqual(check_coherent_reduction_contract(source), [])

    def test_negative_controls_catch_cas_loop_and_host_visible_regressions(self):
        resident = (ROOT / "core/GpuResidentFrame.private.h").read_text(encoding="utf-8")
        # 1. Re-introducing an accumulateEnergy CAS loop must fail immediately.
        cas_regression = resident + (
            '\nconst char* bad = R"glsl(\n'
            'void accumulateEnergy(uint slot, float delta) {\n'
            '  uint oldBits = s[slot];\n'
            '  while (atomicCompSwap(s[slot], oldBits, floatBitsToUint(uintBitsToFloat(oldBits) + delta)) != oldBits) {}\n'
            '}\n)glsl";\n'
        )
        self.assertTrue(check_resident_frame_contract(cas_regression))

        # 2. Moving status back to raw HOST_VISIBLE must fail immediately.
        host_status = resident.replace(
            "status=std::make_unique<Buffer>(context,gpu_resident::words*4,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);",
            "status=std::make_unique<Buffer>(context,gpu_resident::words*4,host,preferred);",
            1,
        )
        self.assertNotEqual(host_status, resident)
        self.assertTrue(check_resident_frame_contract(host_status))

        # 3. Moving postprocess integration_ back to HOST_VISIBLE must fail.
        postprocess = (ROOT / "core/GpuPostprocess.private.h").read_text(encoding="utf-8")
        bad_post = postprocess.replace(
            "integration_=std::make_unique<Buffer>(context,powerHistory32_?16ull:uint64_t(layout_.cells)*(tbd?config.integrationCpis:1u)*8,\n"
            "   VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);",
            "integration_=std::make_unique<Buffer>(context,16ull,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT);",
            1,
        )
        self.assertNotEqual(bad_post, postprocess)
        self.assertTrue(check_postprocess_contract(bad_post))

        # 4. Dropping gatherTiledSource in portable VulkanBackend must fail.
        portable = (ROOT / "src/process/ambiguity/VulkanBackend.cpp").read_text(encoding="utf-8")
        bad_portable = portable.replace("gatherTiled ? gatherTiledSource : gatherSource", "gatherSource", 1)
        self.assertNotEqual(bad_portable, portable)
        self.assertTrue(check_portable_vulkan_backend_contract(bad_portable))

        # 5. Disabling discrete auto-staging in CoherentReductionVulkan must fail.
        coherent = (ROOT / "src/process/integration/CoherentReductionVulkan.private.h").read_text(encoding="utf-8")
        bad_coherent = coherent.replace(
            "return candidate.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU;",
            "return false;",
        )
        self.assertNotEqual(bad_coherent, coherent)
        self.assertTrue(check_coherent_reduction_contract(bad_coherent))


if __name__ == "__main__":
    unittest.main()
