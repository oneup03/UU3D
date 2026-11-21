/* Vtable slot indices of ID3D12GraphicsCommandList*, taken from the C interface
   declarations in d3d12.h (offsetof on the *Vtbl structs) so nothing is
   hand-counted. Used by the harness to count which command-list methods the FSR
   backend calls during a dispatch. */
#define CINTERFACE
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stddef.h>
#include <d3d12.h>

#define VT_INDEX(iface, method) ((unsigned)(offsetof(iface##Vtbl, method) / sizeof(void*)))
#define VT_COUNT(iface) ((unsigned)(sizeof(iface##Vtbl) / sizeof(void*)))

const unsigned ffxh_vt_Dispatch = VT_INDEX(ID3D12GraphicsCommandList, Dispatch);
const unsigned ffxh_vt_CopyTextureRegion = VT_INDEX(ID3D12GraphicsCommandList, CopyTextureRegion);
const unsigned ffxh_vt_CopyResource = VT_INDEX(ID3D12GraphicsCommandList, CopyResource);
const unsigned ffxh_vt_SetPipelineState = VT_INDEX(ID3D12GraphicsCommandList, SetPipelineState);
const unsigned ffxh_vt_ResourceBarrier = VT_INDEX(ID3D12GraphicsCommandList, ResourceBarrier);
const unsigned ffxh_vt_SetDescriptorHeaps = VT_INDEX(ID3D12GraphicsCommandList, SetDescriptorHeaps);
const unsigned ffxh_vt_SetComputeRootSignature = VT_INDEX(ID3D12GraphicsCommandList, SetComputeRootSignature);
const unsigned ffxh_vt_SetGraphicsRootSignature = VT_INDEX(ID3D12GraphicsCommandList, SetGraphicsRootSignature);
const unsigned ffxh_vt_SetComputeRootDescriptorTable = VT_INDEX(ID3D12GraphicsCommandList, SetComputeRootDescriptorTable);
const unsigned ffxh_vt_SetComputeRootConstantBufferView = VT_INDEX(ID3D12GraphicsCommandList, SetComputeRootConstantBufferView);
const unsigned ffxh_vt_SetComputeRoot32BitConstants = VT_INDEX(ID3D12GraphicsCommandList, SetComputeRoot32BitConstants);
const unsigned ffxh_vt_ClearUnorderedAccessViewFloat = VT_INDEX(ID3D12GraphicsCommandList, ClearUnorderedAccessViewFloat);
const unsigned ffxh_vt_ClearUnorderedAccessViewUint = VT_INDEX(ID3D12GraphicsCommandList, ClearUnorderedAccessViewUint);
const unsigned ffxh_vt_OMSetRenderTargets = VT_INDEX(ID3D12GraphicsCommandList, OMSetRenderTargets);
const unsigned ffxh_vt_RSSetViewports = VT_INDEX(ID3D12GraphicsCommandList, RSSetViewports);
const unsigned ffxh_vt_DiscardResource = VT_INDEX(ID3D12GraphicsCommandList, DiscardResource);
const unsigned ffxh_vt_Barrier = VT_INDEX(ID3D12GraphicsCommandList7, Barrier);

const unsigned ffxh_vt_count[11] = {
    VT_COUNT(ID3D12GraphicsCommandList),  VT_COUNT(ID3D12GraphicsCommandList1), VT_COUNT(ID3D12GraphicsCommandList2),
    VT_COUNT(ID3D12GraphicsCommandList3), VT_COUNT(ID3D12GraphicsCommandList4), VT_COUNT(ID3D12GraphicsCommandList5),
    VT_COUNT(ID3D12GraphicsCommandList6), VT_COUNT(ID3D12GraphicsCommandList7), VT_COUNT(ID3D12GraphicsCommandList8),
    VT_COUNT(ID3D12GraphicsCommandList9), VT_COUNT(ID3D12GraphicsCommandList10),
};
