#!/usr/bin/env python3
"""Generate the Xbox-layout function tables of the d3d12_xs proxy objects.

A title built against the Xbox D3D12 headers calls every method through a function table whose
order is not the PC D3D12 order (Xbox-only methods sit between and inside the PC ones). This
script reads two headers:

  * the Xbox Series header (d3d12_xs.h from the GDKX, used under Microsoft's authorization). Only
    facts are taken from it: interface names and IIDs, the slot order of each function table, and
    each method's name, return type and parameter types. Nothing from it is copied into the output
    verbatim beyond those names, and the header itself is never committed.
  * the toolchain's PC <d3d12.h>, which the shim is compiled against.

For every slot of the chosen Xbox interfaces it emits one of:
  * a typed forwarder to the PC method of the same name, when the Xbox and PC signatures are
    equivalent (the PC types are used, so the compiler handles struct returns and the calling
    convention); interface-pointer parameters are unwrapped and (REFIID, void**) results wrapped.
    A forward is refused when a parameter is a structure, or a pointer or array of one, that
    contains an interface pointer, a GPU virtual address, or a CPU or GPU descriptor handle
    (nested structures included). State-object subobjects are included: their payload pointer is
    untyped and the payload structures hold interface pointers. Those slots are logged stubs
    unless CUSTOM names a hand-written function;
  * a shared IUnknown/GetDevice slot implemented in xbox_facade.cpp;
  * a stub that logs BX_VTABLE_STUB_LOG and returns a neutral value, for Xbox-only methods, for
    methods whose signatures differ, and for the refused forwards above.

Usage: python3 shims/d3d12_xs/tools/gen_xbox_tables.py /path/to/d3d12_xs.h [path/to/pc/d3d12.h]
"""
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import gen_proxy  # noqa: E402  (PC header parser shared with the PC proxy generator)

OUT_DIR = Path(__file__).resolve().parents[1]

# Xbox leaf interface -> (PC interface the host object must provide, C++ family tag)
FAMILIES = {
    "ID3D12Device11": ("ID3D12Device10", "Device"),
    "ID3D12Resource2": ("ID3D12Resource2", "Resource"),
    "ID3D12Heap1": ("ID3D12Heap", "Heap"),             # Mullion answers ID3D12Heap, not Heap1
    "ID3D12Fence1": ("ID3D12Fence", "Fence"),          # a host may answer ID3D12Fence, not Fence1
    "ID3D12DescriptorHeap": ("ID3D12DescriptorHeap", "DescriptorHeap"),
    "ID3D12RootSignature": ("ID3D12RootSignature", "RootSignature"),
    "ID3D12PipelineState": ("ID3D12PipelineState", "PipelineState"),
    "ID3D12CommandAllocator": ("ID3D12CommandAllocator", "CommandAllocator"),
    "ID3D12QueryHeap": ("ID3D12QueryHeap", "QueryHeap"),
    "ID3D12CommandSignature": ("ID3D12CommandSignature", "CommandSignature"),
    "ID3D12CommandQueue": ("ID3D12CommandQueue", "CommandQueue"),
    "ID3D12GraphicsCommandList8": ("ID3D12GraphicsCommandList7", "GraphicsCommandList"),
}
# Xbox-only slots implemented by hand in xbox_facade.cpp: family -> {method: function}.
CUSTOM = {
    "Device": {"CreateCommandQueueX": "bx_xbox_device_create_command_queue_x",
               "CreateCommandListX": "bx_xbox_device_create_command_list_x",
               "SetFrameIntervalX": "bx_xbox_device_set_frame_interval_x",
               "ScheduleFrameEventX": "bx_xbox_device_schedule_frame_event_x",
               "WaitFrameEventX": "bx_xbox_device_wait_frame_event_x",
               "CreatePlacedResourceX": "bx_xbox_device_create_placed_resource_x",
               "CreatePlacedResourceX1": "bx_xbox_device_create_placed_resource_x1",
               "GetFrameStatisticsX": "bx_xbox_device_get_frame_statistics_x",
               "CreateCommittedResourceX": "bx_xbox_device_create_committed_resource_x",
               "CreateDescriptorHeap": "bx_xbox_device_create_descriptor_heap",
               "GetDescriptorHandleIncrementSize": "bx_xbox_device_get_descriptor_handle_increment_size",
               "CreateConstantBufferView": "bx_xbox_device_create_constant_buffer_view",
               "CreateSampler": "bx_xbox_device_create_sampler",
               "CopyDescriptorsSimple": "bx_xbox_device_copy_descriptors_simple",
               "CopyDescriptors": "bx_xbox_device_copy_descriptors",
               "CreateCommandSignature": "bx_xbox_device_create_command_signature",
               "CreateRootSignature": "bx_xbox_device_create_root_signature",
               "CreatePipelineState": "bx_xbox_device_create_pipeline_state",
               "DeserializeGraphicsPipelineStateX": "bx_xbox_device_deserialize_graphics_pipeline_state_x",
               "CreateDerivedGraphicsPipelineStateX": "bx_xbox_device_create_derived_graphics_pipeline_state_x",
               "CreateDerivedComputePipelineStateX": "bx_xbox_device_create_derived_compute_pipeline_state_x",
               "DeserializeComputePipelineStateX": "bx_xbox_device_deserialize_compute_pipeline_state_x",
               "CreateSamplerX": "bx_xbox_device_create_sampler_x",
               "RegisterPagePoolX": "bx_xbox_device_register_page_pool_x",
               "UnregisterPagePoolX": "bx_xbox_device_unregister_page_pool_x",
               "CreateComputePipelineState": "bx_xbox_device_create_compute_pipeline_state",
               "CreateGraphicsPipelineState": "bx_xbox_device_create_graphics_pipeline_state",
               "CreateComputePipelineStateX": "bx_xbox_device_create_compute_pipeline_state_x",
               "CreateGraphicsPipelineStateX": "bx_xbox_device_create_graphics_pipeline_state_x",
               "GetResourceAllocationInfo": "bx_xbox_device_get_resource_allocation_info",
               "GetResourceAllocationInfo1": "bx_xbox_device_get_resource_allocation_info1",
               "GetResourceAllocationInfo2": "bx_xbox_device_get_resource_allocation_info2",
               "CreatePlacedResource": "bx_xbox_device_create_placed_resource",
               "CreateReservedResource": "bx_xbox_device_create_reserved_resource",
               "CreateReservedResource1": "bx_xbox_device_create_reserved_resource1",
               "CreateReservedResource2": "bx_xbox_device_create_reserved_resource2",
               "CreatePlacedResource1": "bx_xbox_device_create_placed_resource1",
               "CreatePlacedResource2": "bx_xbox_device_create_placed_resource2",
               "CreateHeap": "bx_xbox_device_create_heap",
               "CreateHeap1": "bx_xbox_device_create_heap1",
               "CreateCommandQueue": "bx_xbox_device_create_command_queue",
               "CreateCommandQueue1": "bx_xbox_device_create_command_queue1",
               "GetCopyableFootprints": "bx_xbox_device_get_copyable_footprints",
               "GetCopyableFootprints1": "bx_xbox_device_get_copyable_footprints1",
               "CreateShaderResourceView": "bx_xbox_device_create_shader_resource_view",
               "CreateUnorderedAccessView": "bx_xbox_device_create_unordered_access_view",
               "CreateRenderTargetView": "bx_xbox_device_create_render_target_view",
               "CreateDepthStencilView": "bx_xbox_device_create_depth_stencil_view",
               "CreateCommittedResource": "bx_xbox_device_create_committed_resource",
               "CreateCommittedResource1": "bx_xbox_device_create_committed_resource1",
               "CreateCommittedResource2": "bx_xbox_device_create_committed_resource2",
               "CreateCommittedResource3": "bx_xbox_device_create_committed_resource3",
               "CreatePlacedRawShaderResourceViewX": "bx_xbox_device_create_placed_raw_srv_x",
               "CreatePlacedRawUnorderedAccessViewX": "bx_xbox_device_create_placed_raw_uav_x",
               "CreatePlacedShaderResourceViewX": "bx_xbox_device_create_placed_srv_x",
               "CreatePlacedUnorderedAccessViewX": "bx_xbox_device_create_placed_uav_x"},
    "Resource": {"GetGPUVirtualAddress": "bx_xbox_resource_get_gpu_virtual_address",
                 "Map": "bx_xbox_resource_map", "Unmap": "bx_xbox_resource_unmap",
                 "GetDesc": "bx_xbox_resource_get_desc", "GetDesc1": "bx_xbox_resource_get_desc1"},
    "Fence": {"GetGpuAddressX": "bx_xbox_fence_get_gpu_address_x", "Signal": "bx_xbox_fence_signal",
              "GetCreationFlags": "bx_xbox_fence_get_creation_flags"},
    "Heap": {"GetProtectedResourceSession": "bx_xbox_heap_get_protected_resource_session"},
    "CommandQueue": {"ExecuteCommandLists": "bx_xbox_queue_execute_command_lists",
                     "Signal": "bx_xbox_queue_signal", "Wait": "bx_xbox_queue_wait",
                     "PresentX": "bx_xbox_queue_present_x",
                     "CopyPageMappingsBatchX": "bx_xbox_queue_copy_page_mappings_batch_x",
                     "CopyPageMappingsX": "bx_xbox_queue_copy_page_mappings_x",
                     "ClearPageMappingsX": "bx_xbox_queue_clear_page_mappings_x",
                     "ExecuteCommandLists2X": "bx_xbox_queue_execute_command_lists2_x"},
    "CommandAllocator": {"SetAllocatorCallbackX": "bx_xbox_allocator_set_callback_x",
                         "Reset": "bx_xbox_allocator_reset"},
    "DescriptorHeap": {"GetCPUDescriptorHandleForHeapStart": "bx_xbox_heap_cpu_start",
                       "GetGPUDescriptorHandleForHeapStart": "bx_xbox_heap_gpu_start",
                       "GetDesc": "bx_xbox_heap_get_desc"},
    "GraphicsCommandList": {"ResourceBarrier": "bx_xbox_list_resource_barrier",
                            "CopyTextureRegion": "bx_xbox_list_copy_texture_region",
                            "CopyBufferRegion": "bx_xbox_list_copy_buffer_region",
                            # Methods that name a buffer with an offset: the buffer may be title
                            # memory, resolved where its pages are now (unified_operands.cpp).
                            "ResolveQueryData": "bx_xbox_list_resolve_query_data",
                            "SetPredication": "bx_xbox_list_set_predication",
                            "AtomicCopyBufferUINT": "bx_xbox_list_atomic_copy_buffer_uint",
                            "AtomicCopyBufferUINT64": "bx_xbox_list_atomic_copy_buffer_uint64",
                            "CopyResource": "bx_xbox_list_copy_resource",
                            "ResolveSubresource": "bx_xbox_list_resolve_subresource",
                            "CopyTextureRegionX": "bx_xbox_list_copy_texture_region_x",
                            "AllocateFromCommandAllocatorX": "bx_xbox_list_allocate_from_command_allocator_x",
                            "Barrier": "bx_xbox_list_barrier",
                            "BeginRenderPass": "bx_xbox_list_begin_render_pass",
                            "DispatchRays": "bx_xbox_list_dispatch_rays",
                            "BuildRaytracingAccelerationStructure": "bx_xbox_list_build_raytracing_acceleration_structure",
                            "EmitRaytracingAccelerationStructurePostbuildInfo": "bx_xbox_list_emit_raytracing_postbuild_info",
                            "WriteBufferImmediate": "bx_xbox_list_write_buffer_immediate",
                            "SOSetTargets": "bx_xbox_list_so_set_targets",
                            "OMSetRenderTargets": "bx_xbox_list_om_set_render_targets",
                            "IASetVertexBuffers": "bx_xbox_list_ia_set_vertex_buffers",
                            "IASetPrimitiveTopology": "bx_xbox_list_ia_set_primitive_topology",
                            "SetDescriptorHeaps": "bx_xbox_list_set_descriptor_heaps",
                            "SetGraphicsRootDescriptorTable": "bx_xbox_list_set_graphics_root_descriptor_table",
                            "SetComputeRootDescriptorTable": "bx_xbox_list_set_compute_root_descriptor_table",
                            "SetGraphicsRootShaderResourceView": "bx_xbox_list_set_graphics_root_shader_resource_view",
                            "SetGraphicsRootConstantBufferView": "bx_xbox_list_set_graphics_root_constant_buffer_view",
                            "SetComputeRootShaderResourceView": "bx_xbox_list_set_compute_root_shader_resource_view",
                            "SetComputeRootConstantBufferView": "bx_xbox_list_set_compute_root_constant_buffer_view",
                            "IASetIndexBuffer": "bx_xbox_list_ia_set_index_buffer",
                            "SetPipelineState": "bx_xbox_list_set_pipeline_state",
                            "Reset": "bx_xbox_list_reset",
                            "ResetX": "bx_xbox_list_reset_x",
                            "Wait64BitValueX": "bx_xbox_list_wait64_x",
                            "Wait32BitValueX": "bx_xbox_list_wait32_x",
                            "Write32BitValueBottomOfPipeX": "bx_xbox_list_write32_bop_x",
                            "Write64BitValueBottomOfPipeX": "bx_xbox_list_write64_bop_x",
                            "Write32BitValueTopOfPipeX": "bx_xbox_list_write32_top_x",
                            "Write64BitValueTopOfPipeX": "bx_xbox_list_write64_top_x",
                            "SyncTopOfPipeX": "bx_xbox_list_sync_x",
                            "SyncBottomOfPipeX": "bx_xbox_list_sync_x",
                            "DrawInstanced": "bx_xbox_list_draw_instanced",
                            "DrawIndexedInstanced": "bx_xbox_list_draw_indexed_instanced",
                            "Dispatch": "bx_xbox_list_dispatch",
                            "DispatchX": "bx_xbox_list_dispatch_x",
                            "DispatchMesh": "bx_xbox_list_dispatch_mesh",
                            "DispatchMeshX": "bx_xbox_list_dispatch_mesh_x",
                            "CopyResourceX": "bx_xbox_list_copy_resource_x",
                            "ExecuteIndirect": "bx_xbox_list_execute_indirect"},
}
SHARED = {"QueryInterface": "bx_xbox_query_interface", "AddRef": "bx_xbox_add_ref",
          "Release": "bx_xbox_release", "GetDevice": "bx_xbox_get_device"}
# Interfaces whose pointers a forwarded call must unwrap from an Xbox object to its host.
WRAPPABLE = re.compile(r"^(const\s+)?(ID3D12\w+|IUnknown)\s*\*$")
WRAPPABLE_ARRAY = re.compile(r"^(ID3D12\w+)\s*\*\s*const\s*\*$")


def strip_sal(text):
    text = re.sub(r"//[^\n]*", "", text)
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    # SAL annotations, including arguments with nested parentheses such as sizeof(UINT).
    out, i = [], 0
    for m in re.finditer(r"\b_[A-Za-z]\w*_\b", text):
        if m.start() < i:
            continue
        out.append(text[i:m.start()])
        j = m.end()
        while j < len(text) and text[j] == " ":
            j += 1
        if j < len(text) and text[j] == "(":
            depth = 0
            while j < len(text):
                depth += {"(": 1, ")": -1}.get(text[j], 0)
                j += 1
                if depth == 0:
                    break
        i = j
    out.append(text[i:])
    return " ".join("".join(out).split())


def canon(t):
    """Canonical spelling for comparing an Xbox and a PC parameter or return type."""
    t = " ".join(t.split())
    t = re.sub(r"\s*\*\s*", "*", t)
    t = re.sub(r"\s*&\s*", "&", t)
    t = t.replace("LPCWSTR", "const WCHAR*").replace("LPCSTR", "const char*")
    t = re.sub(r"\bWINBOOL\b", "BOOL", t)
    t = re.sub(r"\bFLOAT\b", "float", t)
    t = re.sub(r"^const IID&$", "REFIID", t)
    t = re.sub(r"^const GUID&$", "REFGUID", t)
    if "*" not in t and "&" not in t and "[" not in t:
        t = re.sub(r"^const ", "", t)          # top-level const on a by-value parameter
    return t


def xbox_param_type(p):
    p = " ".join(p.split())
    m = re.match(r"^(.*?)(\w+)(\[[^\]]*\])$", p)
    if m:
        return canon(m.group(1)) + m.group(3)
    m = re.match(r"^(.*[\s\*&])(\w+)$", p)
    return canon(m.group(1) if m else p)


def parse_xbox(text):
    iids = {m.group(1): m.groups()[1:] for m in re.finditer(
        r"^D3DINTERFACE\((\w+),\s*(\w+),\s*(\w+),\s*(\w+),\s*(\w+),\s*(\w+),\s*(\w+),\s*(\w+),"
        r"\s*(\w+),\s*(\w+),\s*(\w+),\s*(\w+)\)", text, re.M)}
    bases = {m.group(1): m.group(2) for m in re.finditer(
        r"^D3DINTERFACE\((\w+),[^)]*\)\s*:\s*public\s+(\w+)", text, re.M)}
    tables = {}
    for m in re.finditer(r"struct\s+(\w+)_Function_Table\s*\{((?:(?!struct\s+\w+_Function_Table\b).)*?)\n\s*\};", text, re.S):
        entries = []
        for decl in re.split(r";\s*\n", m.group(2) + "\n"):
            decl = strip_sal(decl).rstrip(";").strip()
            b = re.match(r"^(\w+)_Function_Table\s+\w+$", decl)
            if b:
                entries.append(("base", b.group(1)))
                continue
            f = re.match(r"^(.*?)\(\s*D3DAPI\s*\*\s*(\w+)\s*\)\s*\((.*)\)$", decl, re.S)
            if f:
                params = [x.strip() for x in f.group(3).split(",") if x.strip() and x.strip() != "void"]
                entries.append(("fn", (f.group(2), canon(f.group(1)), [xbox_param_type(p) for p in params])))
        tables[m.group(1)] = entries
    return iids, bases, tables


def flatten(tables, name):
    out = []
    for kind, v in tables.get(name, []):
        out += flatten(tables, v) if kind == "base" else [v]
    return out


def table_name(iface):
    return "D3D12" + iface[len("ID3D12"):] if iface.startswith("ID3D12") else iface


def pc_methods(interfaces, leaf):
    methods = {}
    for iface in gen_proxy.chain_of(interfaces, leaf):
        for ret, name, params in interfaces[iface][1]:
            methods.setdefault(name, (iface, ret, params))
    return methods


def classify(xret, xparams, pc):
    """Returns ('forward', struct_return) when the Xbox slot can call the PC method, else None."""
    _, pret, pparams = pc
    pp = [canon(t) + a for t, a in pparams]
    xp = xparams[1:]                                       # drop the explicit Xbox `this`
    pr = canon(pret)
    if xp == pp and (xret == pr or (xret == "void" and pr in ("void", "HRESULT"))):
        return ("forward", False)
    if pr.endswith("*") and pp and pp[0] == pr and pr[:-1] == xret and xp == pp[1:]:
        return ("forward", True)                           # Xbox returns by value, PC by pointer
    if xret == "void" and pr.endswith("*") and pp and pp[0] == pr and xp == pp:
        return ("forward", False)                          # Xbox out-pointer, PC returns that pointer
    return None


def emit_forward(family, slot, name, pc, struct_return):
    iface, pret, pparams = pc
    params = list(pparams)
    ret = pret[:-1].strip() if struct_return else pret
    if struct_return:
        params = params[1:]
    decl, call, pre, post = [], [], [], []
    for i, (t, arr) in enumerate(params):
        decl.append(f"{t} a{i}{arr}")
        translate = {"D3D12_CPU_DESCRIPTOR_HANDLE": "bx_xbox_host_cpu_handle",
                     "D3D12_GPU_DESCRIPTOR_HANDLE": "bx_xbox_host_gpu_handle",
                     "D3D12_GPU_VIRTUAL_ADDRESS": "bx_xbox_host_gpu_va"}.get(canon(t)) if not arr else None
        if translate:
            call.append(f"{translate}(a{i})")
        elif WRAPPABLE.match(t) and not arr:
            call.append(f"bx_xbox_unwrap_as<{WRAPPABLE.match(t).group(2)}>(a{i})")
        elif WRAPPABLE_ARRAY.match(t) and not arr:
            elem = WRAPPABLE_ARRAY.match(t).group(1)
            pre.append(f"BxXboxUnwrapArray<{elem}> u{i}(a{i}, {find_count(params, i, name)});")
            pre.append(f"if (!u{i}.ok()) return {failure_value(ret)};")
            call.append(f"u{i}.data()")
        else:
            call.append(f"a{i}")
    wrap_out = len(params) >= 2 and canon(params[-2][0]) == "REFIID" and canon(params[-1][0]) == "void**"
    host = f"bx_xbox_host<{iface}>(self)"
    lines = [f"static {ret} STDMETHODCALLTYPE x_{family}_{slot}(void* self{''.join(', ' + d for d in decl)}) {{",
             f'    BX_D3D_TRACE("Xbox{family}", "{name}");']
    lines += ["    " + p for p in pre]
    if struct_return:
        lines += [f"    {ret} result{{}};", f"    {host}->{name}(&result{''.join(', ' + c for c in call)});",
                  "    return result;"]
    elif ret == "void":
        lines.append(f"    {host}->{name}({', '.join(call)});")
    elif wrap_out and ret == "HRESULT":
        n = len(params)
        # The host is asked for a PC interface: a title may name an Xbox-only interface ID.
        call[n - 2] = f"bx_xbox_host_riid(a{n - 2})"
        lines += [f"    HRESULT hr = {host}->{name}({', '.join(call)});",
                  f'    if (FAILED(hr)) bx_xbox_log_host_failure("Xbox{family}", "{name}", hr);',
                  f"    return bx_xbox_wrap_result(hr, a{n - 2}, a{n - 1});"]
    elif ret == "HRESULT":
        lines += [f"    HRESULT hr = {host}->{name}({', '.join(call)});",
                  f'    if (FAILED(hr)) bx_xbox_log_host_failure("Xbox{family}", "{name}", hr);',
                  "    return hr;"]
    else:
        lines.append(f"    return {host}->{name}({', '.join(call)});")
    return lines + ["}"]


def find_count(params, index, name=""):
    # The element count is the nearest UINT parameter, before the array or (as in
    # SetEventOnMultipleFenceCompletion) after it.
    for j in list(range(index - 1, -1, -1)) + list(range(index + 1, len(params))):
        if canon(params[j][0]) in ("UINT", "UINT32"):
            return f"a{j}"
    sys.exit(f"no element count before array parameter {index} of {name}: {params}")


def failure_value(ret):
    return {"HRESULT": "E_OUTOFMEMORY", "void": ""}.get(ret, "{}")


STRUCT_TYPES = set()   # filled from the Xbox header's `typedef struct` names

# A field of one of these shapes, anywhere inside a parameter structure, would be copied
# unchanged by a plain forward: a wrapper object or a title GPU address would reach the host.
_UNFORWARDABLE_FIELD = re.compile(
    r"\b(?:ID3D12\w+|IUnknown)\s*\*"
    r"|\bD3D12_GPU_VIRTUAL_ADDRESS\b"
    r"|\bD3D12_CPU_DESCRIPTOR_HANDLE\b"
    r"|\bD3D12_GPU_DESCRIPTOR_HANDLE\b"
)
# Subobject payloads (root signatures, collections) are not named by a field; pDesc is void*.
_STATE_SUBOBJECT = "D3D12_STATE_SUBOBJECT"
# Methods whose input structs contain D3D12_GPU_VIRTUAL_ADDRESS fields that D3D12 never
# dereferences (it only inspects counts, formats, flags, and null vs. non-null).
ALLOW_UNTRANSLATED_STRUCT_FORWARD = {
    ("Device", "GetRaytracingAccelerationStructurePrebuildInfo"),
}


def _braced_body(text, open_at):
    """text[open_at] is '{'. Returns the interior and the index just past the matching '}'."""
    depth = 0
    i = open_at
    while i < len(text):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return text[open_at + 1:i], i + 1
        i += 1
    return None, len(text)


def struct_bodies(text):
    """Struct name -> field text, from the Xbox header. Comments are dropped; SAL is not meaningful."""
    cleaned = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    cleaned = re.sub(r"//[^\n]*", "", cleaned)
    found = {}
    for m in re.finditer(r"typedef\s+struct\s+(?:\w+\s*)?\{", cleaned):
        body, end = _braced_body(cleaned, m.end() - 1)
        tail = re.match(r"\s*(\w+)\s*;", cleaned[end:])
        if body is not None and tail:
            found[tail.group(1)] = strip_sal(body)
    for m in re.finditer(r"\bstruct\s+(\w+)\s*\{", cleaned):
        body, _end = _braced_body(cleaned, m.end() - 1)
        if body is not None:
            found.setdefault(m.group(1), strip_sal(body))
    return found


def sensitive_structs(bodies):
    """Structures that (directly or through nested structures) hold an unforwardable field."""
    if not bodies:
        return set()
    name_re = re.compile(r"\b(" + "|".join(re.escape(n) for n in sorted(bodies, key=len, reverse=True)) + r")\b")
    memo = {}

    def holds(name, stack):
        if name in memo:
            return memo[name]
        if name in stack or name not in bodies:
            return False
        body = bodies[name]
        if _UNFORWARDABLE_FIELD.search(body) or (name == _STATE_SUBOBJECT and re.search(r"\bvoid\s*\*", body)):
            memo[name] = True
            return True
        stack.add(name)
        hit = any(other != name and holds(other, stack) for other in set(name_re.findall(body)))
        stack.discard(name)
        memo[name] = hit
        return hit

    return {name for name in bodies if holds(name, set())}


def unforwardable_param(sensitive):
    if not sensitive:
        return None
    return re.compile(r"\b(" + "|".join(re.escape(n) for n in sorted(sensitive, key=len, reverse=True)) + r")\b")


def emit_stub(family, slot, name, xret, reason):
    stub = f'BX_VTABLE_STUB_LOG("Xbox{family}", {slot}u, "{name}");'
    if xret == "HRESULT":
        return [f"/* {reason} */",
                f"static HRESULT STDMETHODCALLTYPE x_{family}_{slot}(void*) {{ {stub} return E_NOTIMPL; }}"]
    if xret in STRUCT_TYPES:
        # A struct returned by value comes back through a hidden pointer passed first; it is
        # handed back unfilled (the stub log says so). Structs of 8 bytes or less are returned in
        # RAX instead; none of the stubbed slots returns one today.
        return [f"/* {reason}; returns struct {xret} */",
                f"static void* STDMETHODCALLTYPE x_{family}_{slot}(void* result, void*) {{ {stub} return result; }}"]
    # Integers, enums, BOOL and pointers come back zero; a void slot ignores the value.
    return [f"/* {reason} */",
            f"static UINT64 STDMETHODCALLTYPE x_{family}_{slot}(void*) {{ {stub} return 0; }}"]


def guid_literal(parts):
    g = [p.lower() for p in parts]
    return (f"{{0x{g[0]}, 0x{g[1]}, 0x{g[2]}, "
            f"{{0x{g[3]}, 0x{g[4]}, 0x{g[5]}, 0x{g[6]}, 0x{g[7]}, 0x{g[8]}, 0x{g[9]}, 0x{g[10]}}}}}")


def chain(bases, leaf):
    out, cur = [], leaf
    while cur in bases:
        out.append(cur)
        cur = bases[cur]
    return out + [cur]


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    xtext = Path(sys.argv[1]).read_text(encoding="utf-8", errors="replace").replace("\r\n", "\n")  # parts of the header use CRLF
    pc_header = sys.argv[2] if len(sys.argv) > 2 else gen_proxy.find_header()
    interfaces = gen_proxy.parse_interfaces(Path(pc_header).read_text(encoding="utf-8", errors="replace"))
    iids, bases, tables = parse_xbox(xtext)
    STRUCT_TYPES.update(re.findall(r"typedef\s+struct\s+(\w+)", xtext))
    STRUCT_TYPES.update(t for t in re.findall(r"^struct\s+(\w+)\s*$", xtext, re.M))
    blocked = unforwardable_param(sensitive_structs(struct_bodies(xtext)))
    blocked_reason = "parameter structure holds an interface pointer, GPU address, or descriptor handle"

    note = ("// Generated by shims/d3d12_xs/tools/gen_xbox_tables.py from the Xbox Series D3D12 header (slot\n"
            "// order, names and types only) and the toolchain's <d3d12.h>. Do not edit by hand.")
    h = [note, "#ifndef BETTERXEN_D3D12_XS_XBOX_TABLES_GENERATED_H",
         "#define BETTERXEN_D3D12_XS_XBOX_TABLES_GENERATED_H", "", '#include "xbox_facade.h"', ""]
    c = [note, '#include "xbox_tables_generated.h"', "", "namespace {", ""]
    summary = []
    for leaf, (pc_leaf, family) in FAMILIES.items():
        slots = flatten(tables, table_name(leaf))
        if not slots:
            sys.exit(f"no Xbox function table for {leaf}")
        pc = pc_methods(interfaces, pc_leaf)
        counts = {"forward": 0, "shared": 0, "stub": 0}
        names = []
        for slot, (name, xret, xparams) in enumerate(slots):
            if name in SHARED or name in CUSTOM.get(family, {}):
                fn = SHARED.get(name) or CUSTOM[family][name]
                names.append(f"reinterpret_cast<const void*>(&{fn})")
                counts["shared"] += 1
                continue
            kind = classify(xret, xparams, pc[name]) if name in pc else None
            # xparams[0] is the Xbox `this`. A structure after it that holds a wrapper or a title
            # address must not be forwarded; CUSTOM (already handled) is the hand-written path.
            holds = bool(
                kind
                and blocked
                and (family, name) not in ALLOW_UNTRANSLATED_STRUCT_FORWARD
                and any(blocked.search(t) for t in xparams[1:])
            )
            if kind and not holds:
                c += emit_forward(family, slot, name, pc[name], kind[1])
                counts["forward"] += 1
            else:
                if holds:
                    reason = blocked_reason
                else:
                    reason = "signature differs from the PC method" if name in pc else "Xbox-only method"
                c += emit_stub(family, slot, name, xret, reason)
                counts["stub"] += 1
            names.append(f"reinterpret_cast<const void*>(&x_{family}_{slot})")
        c += ["", f"const void* const k{family}Table[] = {{"] + [f"    {n}," for n in names] + ["};", ""]
        family_iids = [i for i in chain(bases, leaf) if i in iids and i not in ("IGraphicsUnknown",)]
        c += [f"const IID k{family}Iids[] = {{"] + [f"    {guid_literal(iids[i])}, /* {i} */" for i in family_iids]
        c += ["};", ""]
        h.append(f"extern const BxXboxIface bx_xbox_{family};")
        summary.append(f"{family}: {len(slots)} slots, {counts}")
        c.append(f"/* {leaf}: {len(slots)} slots ({counts['forward']} forwarded, {counts['shared']} shared, "
                 f"{counts['stub']} stubs); hosted on {pc_leaf}. */")
        c += [f"const IID kHost{family} = __uuidof({pc_leaf});", ""]
    c += ["} // namespace", ""]
    for leaf, (pc_leaf, family) in FAMILIES.items():
        size = len(flatten(tables, table_name(leaf)))
        c.append(f'extern const BxXboxIface bx_xbox_{family} = {{"{leaf}", k{family}Iids, '
                 f"sizeof(k{family}Iids) / sizeof(IID), &kHost{family}, k{family}Table, {size}}};")
    c += ["", "extern const BxXboxIface* const bx_xbox_ifaces[] = {"]
    c += [f"    &bx_xbox_{family}," for _, family in FAMILIES.values()] + ["};",
          f"extern const size_t bx_xbox_iface_count = {len(FAMILIES)};"]
    h += ["", "extern const BxXboxIface* const bx_xbox_ifaces[];", "extern const size_t bx_xbox_iface_count;",
          "", "#endif"]
    (OUT_DIR / "xbox_tables_generated.h").write_text("\n".join(h) + "\n")
    (OUT_DIR / "xbox_tables_generated.cpp").write_text("\n".join(c) + "\n")
    print("\n".join(summary))


if __name__ == "__main__":
    main()
