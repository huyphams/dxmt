/*
 * Copyright 2026 Feifan He for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include "d3d12_device.hpp"
#include "d3d12_pageable.hpp"
#include "dxmt_format.hpp"
#include "com/com_pointer.hpp"
#ifndef _WIN32
#include "d3d12_shared_native.hpp"
#include <unistd.h>
#endif

namespace dxmt {

/* Changed for VMPal, 2026-12-20: Neptune's guest driver sets this bit of a texture's flags, which Direct3D 12 doesn't
 * use, when it was made without castable formats (CreateCommittedResource3, CreatePlacedResource2): its description
 * can't say so. Older drivers drop the list and say nothing. */
constexpr UINT kNoCastableFormats = 0x20000000;

/* Metal can compress a texture without PixelFormatView. GetResourceAllocationInfo and creation must agree on
 * its size, so decide from the description before the app makes any views. */
static bool
NeedsPixelFormatView(const D3D12_RESOURCE_DESC &Desc, const MTL_DXGI_FORMAT_DESC &Format, WMTTextureUsage Usage) {
  if (!(Desc.Flags & kNoCastableFormats))
    return true;
  /* Never compressed, or the same with it. */
  if ((Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) ||
      (Format.Flag & (MTL_DXGI_FORMAT_BC | MTL_DXGI_FORMAT_DEPTH_PLANER | MTL_DXGI_FORMAT_STENCIL_PLANER)))
    return true;
  if (Usage & WMTTextureUsageShaderAtomic)
    return true;
  /* Read and written at once, as if uncompressed. */
  if (Desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_SIMULTANEOUS_ACCESS | D3D12_RESOURCE_FLAG_ALLOW_CROSS_ADAPTER))
    return true;
  /* Even without a cast list, typeless textures can have views such as RGBA8Uint over RGBA8Unorm. */
  if (Format.Flag & MTL_DXGI_FORMAT_TYPELESS)
    return true;
  /* ClearUnorderedAccessViewUint writes raw bits through an unsigned view, including R32Uint for RG11B10Float.
   * Converting the clear to floats loses NaN payloads. */
  if ((Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
      MTLGetUnsignedIntegerFormat(Format.PixelFormat) != Format.PixelFormat)
    return true;
  /* CopyTextureRegion reinterprets R32_UINT and R32_SINT as R9G9B9E5_SHAREDEXP and back with a blit, and integer clears
   * write that as R32Uint. */
  return Format.PixelFormat == WMTPixelFormatR32Uint || Format.PixelFormat == WMTPixelFormatR32Sint ||
         Format.PixelFormat == WMTPixelFormatRGB9E5Float;
}

HRESULT
PopulateWMTTextureInfo(WMT::Device Device, WMTTextureInfo &InfoOut, const D3D12_RESOURCE_DESC &Desc) {
  MTL_DXGI_FORMAT_DESC Format;
  HRESULT hr = MTLQueryDXGIFormat(Device, Desc.Format, Format);
  if (FAILED(hr))
    return hr;

  InfoOut.pixel_format = Format.PixelFormat;

  if (Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) {
    switch (Format.PixelFormat) {
    case WMTPixelFormatR32Uint:
    case WMTPixelFormatR32Sint:
    case WMTPixelFormatR32Float:
      InfoOut.pixel_format = WMTPixelFormatDepth32Float;
      break;
    case WMTPixelFormatR16Uint:
    case WMTPixelFormatR16Sint:
    case WMTPixelFormatR16Float:
    case WMTPixelFormatR16Unorm:
    case WMTPixelFormatR16Snorm:
      InfoOut.pixel_format = WMTPixelFormatDepth16Unorm;
      break;
    default:
      break;
    }
  }

  switch (Desc.Dimension) {
  default:
    return E_INVALIDARG;
  case D3D12_RESOURCE_DIMENSION_TEXTURE1D: {
    if (Format.Flag & (MTL_DXGI_FORMAT_BC | MTL_DXGI_FORMAT_DEPTH_PLANER | MTL_DXGI_FORMAT_STENCIL_PLANER))
      return E_INVALIDARG;
    InfoOut.width = Desc.Width;
    InfoOut.height = 1;
    InfoOut.depth = 1;
    InfoOut.array_length = Desc.DepthOrArraySize;
    if (Desc.DepthOrArraySize > 1)
      InfoOut.type = WMTTextureType2DArray;
    else
      InfoOut.type = WMTTextureType2D;
    InfoOut.sample_count = 1;
    break;
  }
  case D3D12_RESOURCE_DIMENSION_TEXTURE2D: {
    InfoOut.width = Desc.Width;
    InfoOut.height = Desc.Height;
    InfoOut.depth = 1;
    InfoOut.array_length = Desc.DepthOrArraySize;
    if (Desc.SampleDesc.Count == 0)
      return E_INVALIDARG;
    if (Desc.SampleDesc.Count > 1) {
      if (Desc.DepthOrArraySize > 1)
        InfoOut.type = WMTTextureType2DMultisampleArray;
      else
        InfoOut.type = WMTTextureType2DMultisample;
      InfoOut.sample_count = Desc.SampleDesc.Count;
    } else {
      if (Desc.DepthOrArraySize > 1)
        InfoOut.type = WMTTextureType2DArray;
      else
        InfoOut.type = WMTTextureType2D;
      InfoOut.sample_count = 1;
    }
    break;
  }
  case D3D12_RESOURCE_DIMENSION_TEXTURE3D: {
    InfoOut.width = Desc.Width;
    InfoOut.height = Desc.Height;
    InfoOut.depth = Desc.DepthOrArraySize;
    InfoOut.array_length = 1;
    InfoOut.type = WMTTextureType3D;
    InfoOut.sample_count = 1;
    break;
  }
  }

  InfoOut.mipmap_level_count = 32 - __builtin_clz(InfoOut.width | InfoOut.height | InfoOut.depth);
  if (Desc.MipLevels)
    InfoOut.mipmap_level_count = std::min<uint32_t>(InfoOut.mipmap_level_count, Desc.MipLevels);

  WMTTextureUsage Usage = WMTTextureUsageUnknown;
  if (Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
    Usage |= WMTTextureUsageRenderTarget;
  if (Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
    Usage |= WMTTextureUsageRenderTarget;
  if (Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) {
    Usage |= WMTTextureUsageShaderRead | WMTTextureUsageShaderWrite;
    if (Format.PixelFormat == WMTPixelFormatR32Uint || Format.PixelFormat == WMTPixelFormatR32Sint ||
        (Format.PixelFormat == WMTPixelFormatRG32Uint && Device.supportsFamily(WMTGPUFamilyApple8)))
      Usage |= WMTTextureUsageShaderAtomic;
  }
  if (!(Desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))
    Usage |= WMTTextureUsageShaderRead;
  if (NeedsPixelFormatView(Desc, Format, Usage))
    Usage |= WMTTextureUsagePixelFormatView;
  InfoOut.usage = Usage;

  // TODO: decide storage mode
  InfoOut.options = WMTResourceHazardTrackingModeUntracked;

  if (Desc.Alignment) {
    if (Desc.Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT &&
        Desc.Alignment != D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT &&
        (Desc.SampleDesc.Count == 1 || Desc.Alignment != D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT))
      return E_INVALIDARG;

    if (Desc.Alignment == D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT) {
      // Textures with UNKNOWN layout without MSAA and without render-target nor depth-stencil flags may be created with
      // 4KB Alignment
      if (Desc.Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN)
        return E_INVALIDARG;
      if (Desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
        return E_INVALIDARG;
      if (Desc.SampleDesc.Count > 1)
        return E_INVALIDARG;

      WMTTextureInfo info_one_slice = InfoOut;
      info_one_slice.mipmap_level_count = 1;
      info_one_slice.array_length = 1;
      info_one_slice.usage = info_one_slice.usage | WMTTextureUsagePixelFormatView; // without compression's own data
      auto size_and_align = Device.heapTextureSizeAndAlign(info_one_slice);
      // Applications can create smaller aligned resources when the estimated size of the most-detailed mip level is a
      // total of the larger alignment restriction or less.
      if (size_and_align.size > D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)
        return E_INVALIDARG;
    }
  }

  return S_OK;
};

WMTPixelFormat
EncodeComponentMapping(UINT Shader4ComponentMapping, WMTPixelFormat Format) {

#define DX2MTL_SWIZZLE(x) ((x) + 2) % 6

  auto MappingR = DX2MTL_SWIZZLE(Shader4ComponentMapping & 0x7);
  auto MappingG = DX2MTL_SWIZZLE((Shader4ComponentMapping >> 3) & 0x7);
  auto MappingB = DX2MTL_SWIZZLE((Shader4ComponentMapping >> 6) & 0x7);
  auto MappingA = DX2MTL_SWIZZLE((Shader4ComponentMapping >> 9) & 0x7);
  auto DecodedR = GET_SWIZZLE_RED(Format);
  auto DecodedG = GET_SWIZZLE_GREEN(Format);
  auto DecodedB = GET_SWIZZLE_BLUE(Format);
  auto DecodedA = GET_SWIZZLE_ALPHA(Format);
  uint32_t Map[6] = {0, 1, DecodedR, DecodedG, DecodedB, DecodedA};
  return WMTPixelFormat(ENCODE_FORMAT_SWIZZLE(Format, Map[MappingR], Map[MappingG], Map[MappingB], Map[MappingA]));
}

class MTLD3D12Texture : public MTLD3D12Pageable<MTLD3D12Resource> {
  D3D12_RESOURCE_DESC desc_;
  D3D12_HEAP_PROPERTIES heap_props_;
  D3D12_HEAP_FLAGS heap_flags_;
#ifndef _WIN32
  /* A shared texture's descriptor (d3d12_shared_native.hpp), owning its fd. */
  dxn_shared_texture shared_pod_ = {};
#endif

public:
  MTLD3D12Texture(MTLD3D12Device *pDevice) : MTLD3D12Pageable<MTLD3D12Resource>(pDevice) {}

  HRESULT
  Initialize(
      const D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS HeapFlags, const D3D12_RESOURCE_DESC *pDesc,
      D3D12_RESOURCE_STATES InitialState, MTLD3D12Heap *pHeap, UINT64 HeapOffset
  ) {
    // TODO: validate and normalize
    desc_ = *pDesc;
    heap_props_ = *pHeapProps;
    heap_flags_ = HeapFlags;

    switch (InitialState) {
    case D3D12_RESOURCE_STATE_RENDER_TARGET: {
      if (desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
        break;
      return E_INVALIDARG;
    }
    default:
      break;
    }

    WMTTextureInfo texture_info;
    HRESULT hr = PopulateWMTTextureInfo(device_->GetMTLDevice(), texture_info, desc_);
    if (FAILED(hr))
      return hr;
    desc_.Flags = D3D12_RESOURCE_FLAGS(desc_.Flags & ~kNoCastableFormats); // GetDesc's

    if (!desc_.MipLevels)
      desc_.MipLevels = texture_info.mipmap_level_count;

    if (!desc_.Alignment) {
      desc_.Alignment = desc_.SampleDesc.Count > 1 ? D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT
                                                   : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    }

    if (pHeap) {
      auto size_and_align = device_->GetMTLDevice().heapTextureSizeAndAlign(texture_info);
      if (size_and_align.size + HeapOffset > pHeap->GetDesc().SizeInBytes)
        return E_INVALIDARG;
    }

#ifndef _WIN32
    /* Shared: a linear texture over shared memory, which CreateSharedHandle can give another process. */
    if (!pHeap && (HeapFlags & D3D12_HEAP_FLAG_SHARED)) {
      if (IsShareableTexture(device_->GetMTLDevice(), desc_)) {
        hr = AllocateShmTexture(device_->GetMTLDevice(), desc_, texture_info, nullptr, texture, shared_pod_);
        if (FAILED(hr))
          return hr;
        device_->RegisterResidency(texture->current()->texture());
        return S_OK;
      }
      WARN("D3D12Texture: can't share a texture of format ", desc_.Format, " with ", desc_.MipLevels, " mips and ",
           desc_.DepthOrArraySize, " layers");
    }
#endif

    texture = new Texture(texture_info, device_->GetMTLDevice());
    Flags<TextureAllocationFlag> flags = {};
    if (pHeap) {
      texture->rename(texture->allocate(flags, pHeap->heap, pHeap->placement_base + HeapOffset));
    } else {
      texture->rename(texture->allocate(flags));
      device_->RegisterResidency(texture->current()->texture());
    }

    /* Changed for VMPal, 2026-10-29: the twin that a plain-format view of a BC texture sees
     * (MTLD3D12Resource::cast_twin). */
    MTL_DXGI_FORMAT_DESC resource_format;
    if ((desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) &&
        desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE2D && desc_.SampleDesc.Count <= 1 &&
        SUCCEEDED(MTLQueryDXGIFormat(device_->GetMTLDevice(), desc_.Format, resource_format)) &&
        (resource_format.Flag & MTL_DXGI_FORMAT_BC) &&
        (resource_format.BytesPerTexel == 8 || resource_format.BytesPerTexel == 16)) {
      WMTTextureInfo twin_info = texture_info;
      twin_info.pixel_format = resource_format.BytesPerTexel == 8 ? WMTPixelFormatRG32Uint : WMTPixelFormatRGBA32Uint;
      twin_info.width = (texture_info.width + 3) / 4;
      twin_info.height = (texture_info.height + 3) / 4;
      twin_info.mipmap_level_count = std::min<uint32_t>(
          texture_info.mipmap_level_count, 32 - __builtin_clz(twin_info.width | twin_info.height)
      );
      twin_info.usage = WMTTextureUsageShaderRead | WMTTextureUsageShaderWrite | WMTTextureUsagePixelFormatView;
      cast_twin = new Texture(twin_info, device_->GetMTLDevice());
      cast_twin->rename(cast_twin->allocate({}));
      device_->RegisterResidency(cast_twin->current()->texture());
    }

    return S_OK;
  };

#ifndef _WIN32
  /* A texture another process shared (OpenSharedHandle): its descriptor's surface, mapped. */
  HRESULT
  InitializeShared(const dxn_shared_texture &pod) {
    HRESULT hr = DescFromSharedTexture(pod, desc_);
    if (FAILED(hr))
      return hr;
    heap_props_ = {D3D12_HEAP_TYPE_DEFAULT};
    heap_flags_ = D3D12_HEAP_FLAG_SHARED;
    WMTTextureInfo texture_info;
    hr = PopulateWMTTextureInfo(device_->GetMTLDevice(), texture_info, desc_);
    if (FAILED(hr))
      return hr;
    desc_.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    hr = AllocateShmTexture(device_->GetMTLDevice(), desc_, texture_info, &pod, texture, shared_pod_);
    if (FAILED(hr))
      return hr;
    device_->RegisterResidency(texture->current()->texture());
    return S_OK;
  }

  const void *
  SharedDescriptor() override {
    return shared_pod_.magic == DXN_SHARED_TEXTURE_MAGIC ? &shared_pod_ : nullptr;
  }
#endif

  ~MTLD3D12Texture() {
    if (texture && texture->current() && !texture->current()->flags().test(TextureAllocationFlag::AllocatedOnHeap))
      device_->UnregisterResidency(texture->current()->texture());
    if (cast_twin && cast_twin->current())
      device_->UnregisterResidency(cast_twin->current()->texture());
#ifndef _WIN32
    if (shared_pod_.magic == DXN_SHARED_TEXTURE_MAGIC && shared_pod_.fd >= 0)
      close(shared_pod_.fd);
#endif
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12Resource)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D12Resource), riid)) {
      WARN("D3D12Texture: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  virtual HRESULT STDMETHODCALLTYPE
  Map(UINT Subresource, const D3D12_RANGE *pReadRange, void **ppData) {
    if (!IsCpuVisibleHeap(&heap_props_))
      return E_INVALIDARG;
    UINT subresource_count = desc_.MipLevels;
    if (desc_.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)
      subresource_count *= desc_.DepthOrArraySize;
    if (Subresource >= subresource_count)
      return E_INVALIDARG;
    if (ppData || (desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && desc_.MipLevels > 1))
      return E_INVALIDARG;
    return S_OK;
  };

  virtual void STDMETHODCALLTYPE Unmap(UINT Subresource, const D3D12_RANGE *pWrittenRange) {};

  virtual D3D12_RESOURCE_DESC *STDMETHODCALLTYPE
  GetDesc(D3D12_RESOURCE_DESC *__ret) {
    *__ret = desc_;
    return __ret;
  };

  virtual D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE
  GetGPUVirtualAddress() {
    return 0;
  };

  virtual HRESULT STDMETHODCALLTYPE
  WriteToSubresource(
      UINT DstSubresource, const D3D12_BOX *pDstBox, const void *pSrcData, UINT SrcRowPitch, UINT SrcSlicePitch
  ) {
    if (desc_.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)
      SrcSlicePitch = 0;
    if (desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
      return E_INVALIDARG;
    uint32_t Level = 0, Slice = 0, Plane = 0;
    DecomposeSubresource(desc_, DstSubresource, &Level, &Slice, &Plane);
    if (Plane)
      return E_INVALIDARG;
    D3D12_BOX full_box = GetResourceExtent(desc_, Level);
    D3D12_BOX box = pDstBox ? *pDstBox : full_box;

    if (!IsD3D12BoxInBounds(box, full_box))
      return E_INVALIDARG;

    if (box.left == box.right || box.top == box.bottom || box.front == box.back)
      return S_OK;

    MTL_DXGI_FORMAT_DESC Format;
    if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), desc_.Format, Format)))
      return E_INVALIDARG;

    if (Format.Flag & MTL_DXGI_FORMAT_BC) {
      if ((box.left | box.right | box.top | box.bottom) & (Format.BlockSize - 1))
        return E_INVALIDARG;
    }

    texture->current()->texture().replaceRegion(
        {box.left, box.top, box.front}, {box.right - box.left, box.bottom - box.top, box.back - box.front}, Level,
        Slice, pSrcData, SrcRowPitch, SrcSlicePitch
    );
    return S_OK;
  };

  virtual HRESULT STDMETHODCALLTYPE
  ReadFromSubresource(
      void *pDstData, UINT DstRowPitch, UINT DstSlicePitch, UINT SrcSubresource, const D3D12_BOX *pSrcBox
  ) {
    if (desc_.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)
      DstSlicePitch = 0;
    if (desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
      return E_INVALIDARG;
    uint32_t Level = 0, Slice = 0, Plane = 0;
    DecomposeSubresource(desc_, SrcSubresource, &Level, &Slice, &Plane);
    if (Plane)
      return E_INVALIDARG;
    D3D12_BOX full_box = GetResourceExtent(desc_, Level);
    D3D12_BOX box = pSrcBox ? *pSrcBox : full_box;

    if (!IsD3D12BoxInBounds(box, full_box))
      return E_INVALIDARG;

    if (box.left == box.right || box.top == box.bottom || box.front == box.back)
      return S_OK;

    MTL_DXGI_FORMAT_DESC Format;
    if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), desc_.Format, Format)))
      return E_INVALIDARG;

    if (Format.Flag & MTL_DXGI_FORMAT_BC) {
      if ((box.left | box.right | box.top | box.bottom) & (Format.BlockSize - 1))
        return E_INVALIDARG;
    }

    texture->current()->texture().getBytes(
        {box.left, box.top, box.front}, {box.right - box.left, box.bottom - box.top, box.back - box.front}, Level,
        Slice, pDstData, DstRowPitch, DstSlicePitch
    );
    return S_OK;
  };

  virtual HRESULT STDMETHODCALLTYPE
  GetHeapProperties(D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS *pFlags) {
    if (pHeapProps)
      *pHeapProps = heap_props_;
    if (pFlags)
      *pFlags = heap_flags_;
    return S_OK;
  };

  virtual HRESULT STDMETHODCALLTYPE
  CreateShaderResourceView(const D3D12_SHADER_RESOURCE_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) {
    HRESULT hr;
    D3D12_SHADER_RESOURCE_VIEW_DESC ViewDesc;
    if (!pDesc) {
      hr = ExtractEntireResourceViewDescription(desc_, &ViewDesc);
      if (FAILED(hr))
        return hr;
    } else {
      ViewDesc = *pDesc;
      if (ViewDesc.Format == DXGI_FORMAT_UNKNOWN)
        ViewDesc.Format = desc_.Format;
    }

    auto [Heap, Index] = GetShaderVisibleDescriptorHeap(device_, Descriptor);
    TextureViewKey View = texture->fullView;

    TextureViewDescriptor view_descriptor;
    MTL_DXGI_FORMAT_DESC metal_format;
    hr = MTLQueryDXGIFormat(device_->GetMTLDevice(), ViewDesc.Format, metal_format);
    if (FAILED(hr))
      return hr;

    // Relaxed casting lets a block-compressed texture be viewed in a plain format of its block's size, one texel a
    // block; a Metal view can't. The view sees the texture's twin (cast_twin, changed for VMPal, 2026-10-29), and
    // without one reads nothing rather than another texture's worth of memory.
    Texture *target = texture.ptr();
    MTL_DXGI_FORMAT_DESC resource_format;
    if (SUCCEEDED(MTLQueryDXGIFormat(device_->GetMTLDevice(), desc_.Format, resource_format)) &&
        ((resource_format.Flag ^ metal_format.Flag) & MTL_DXGI_FORMAT_BC)) {
      if (cast_twin && !(metal_format.Flag & MTL_DXGI_FORMAT_BC) &&
          metal_format.BytesPerTexel == resource_format.BytesPerTexel) {
        target = cast_twin.ptr();
      } else {
        static std::atomic<bool> said;
        if (!said.exchange(true))
          WARN("CreateShaderResourceView: a ", desc_.Format, " texture viewed as ", ViewDesc.Format,
               " (compressed and plain): an empty view, said once");
        return Heap->AddShaderResourceView(Index, &ViewDesc);
      }
    }

    // A twin may have fewer mips than the texture (a texel is a 4x4 block): a view past them reads nothing.
    bool unviewable = false;
    auto create_view = [&](const TextureViewDescriptor &d) {
      if (target != texture.ptr() && (d.firstMiplevel + d.miplevelCount > target->miplevelCount() ||
                                      d.firstArraySlice + d.arraySize > target->arrayLength())) {
        unviewable = true;
        return target->fullView;
      }
      return target->createView(d);
    };

    view_descriptor.format = EncodeComponentMapping(ViewDesc.Shader4ComponentMapping, metal_format.PixelFormat);

    if (texture->pixelFormat() == WMTPixelFormatDepth32Float || texture->pixelFormat() == WMTPixelFormatDepth16Unorm) {
      view_descriptor.format = EncodeComponentMapping(ViewDesc.Shader4ComponentMapping, texture->pixelFormat());
    }

    FLOAT ResourceMinLODClamp = 0;

    switch (ViewDesc.ViewDimension) {
    case D3D12_SRV_DIMENSION_TEXTURE1D: {
      view_descriptor.type = WMTTextureType2D; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = ViewDesc.Texture1D.MostDetailedMip;
      if (ViewDesc.Texture1D.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.Texture1D.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.Texture1D.MipLevels;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = create_view(view_descriptor);
      ResourceMinLODClamp = ViewDesc.Texture1D.ResourceMinLODClamp;
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture1DArray.MostDetailedMip;
      if (ViewDesc.Texture1DArray.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.Texture1DArray.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.Texture1DArray.MipLevels;
      view_descriptor.firstArraySlice = ViewDesc.Texture1DArray.FirstArraySlice;
      if (ViewDesc.Texture1DArray.ArraySize == ~0u)
        view_descriptor.arraySize = desc_.DepthOrArraySize - ViewDesc.Texture1DArray.FirstArraySlice;
      else
        view_descriptor.arraySize = ViewDesc.Texture1DArray.ArraySize;
      View = create_view(view_descriptor);
      ResourceMinLODClamp = ViewDesc.Texture1DArray.ResourceMinLODClamp;
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2D: {
      view_descriptor.type = WMTTextureType2D; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = ViewDesc.Texture2D.MostDetailedMip;
      if (ViewDesc.Texture2D.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.Texture2D.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.Texture2D.MipLevels;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = create_view(view_descriptor);
      ResourceMinLODClamp = ViewDesc.Texture2D.ResourceMinLODClamp;
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture2DArray.MostDetailedMip;
      if (ViewDesc.Texture2DArray.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.Texture2DArray.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.Texture2DArray.MipLevels;
      view_descriptor.firstArraySlice = ViewDesc.Texture2DArray.FirstArraySlice;
      if (ViewDesc.Texture2DArray.ArraySize == ~0u)
        view_descriptor.arraySize = desc_.DepthOrArraySize - ViewDesc.Texture2DArray.FirstArraySlice;
      else
        view_descriptor.arraySize = ViewDesc.Texture2DArray.ArraySize;
      View = create_view(view_descriptor);
      ResourceMinLODClamp = ViewDesc.Texture2DArray.ResourceMinLODClamp;
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURECUBE: {
      view_descriptor.type = WMTTextureTypeCube; // FIXME: lowering to cube array
      view_descriptor.firstMiplevel = ViewDesc.TextureCube.MostDetailedMip;
      if (ViewDesc.TextureCube.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.TextureCube.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.TextureCube.MipLevels;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 6;
      View = create_view(view_descriptor);
      ResourceMinLODClamp = ViewDesc.TextureCube.ResourceMinLODClamp;
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: {
      view_descriptor.type = WMTTextureTypeCubeArray;
      view_descriptor.firstMiplevel = ViewDesc.TextureCubeArray.MostDetailedMip;
      if (ViewDesc.TextureCubeArray.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.TextureCubeArray.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.TextureCubeArray.MipLevels;
      if (ViewDesc.TextureCubeArray.NumCubes == ~0u)
        view_descriptor.arraySize = desc_.DepthOrArraySize - ViewDesc.TextureCubeArray.First2DArrayFace;
      else
        view_descriptor.arraySize = ViewDesc.TextureCubeArray.NumCubes * 6;
      View = create_view(view_descriptor);
      ResourceMinLODClamp = ViewDesc.TextureCubeArray.ResourceMinLODClamp;
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2DMS: {
      view_descriptor.type = WMTTextureType2DMultisample; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = 0;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = create_view(view_descriptor);
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: {
      view_descriptor.type = WMTTextureType2DMultisampleArray;
      view_descriptor.firstMiplevel = 0;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture2DMSArray.FirstArraySlice;
      if (ViewDesc.Texture2DMSArray.ArraySize == ~0u)
        view_descriptor.arraySize = desc_.DepthOrArraySize - ViewDesc.Texture2DMSArray.FirstArraySlice;
      else
        view_descriptor.arraySize = ViewDesc.Texture2DMSArray.ArraySize;
      View = create_view(view_descriptor);
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE3D: {
      view_descriptor.type = WMTTextureType3D;
      view_descriptor.firstMiplevel = ViewDesc.Texture3D.MostDetailedMip;
      if (ViewDesc.Texture3D.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.Texture3D.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.Texture3D.MipLevels;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = create_view(view_descriptor);
      ResourceMinLODClamp = ViewDesc.Texture3D.ResourceMinLODClamp;
      break;
    }
    default:
      return E_INVALIDARG;
    }

    ResourceMinLODClamp = FLOAT((INT)ResourceMinLODClamp - view_descriptor.firstMiplevel);

    if (unviewable)
      return Heap->AddShaderResourceView(Index, &ViewDesc);
    return Heap->AddShaderResourceView(Index, target, View, ResourceMinLODClamp);
  };

  virtual HRESULT STDMETHODCALLTYPE
  CreateUnorderedAccessView(
      ID3D12Resource *pCounter, const D3D12_UNORDERED_ACCESS_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor
  ) {
    HRESULT hr;
    D3D12_UNORDERED_ACCESS_VIEW_DESC ViewDesc;
    if (!pDesc) {
      hr = ExtractEntireResourceViewDescription(desc_, &ViewDesc);
      if (FAILED(hr))
        return hr;
    } else {
      ViewDesc = *pDesc;
      if (ViewDesc.Format == DXGI_FORMAT_UNKNOWN)
        ViewDesc.Format = desc_.Format;
    }

    auto [Heap, Index] = GetShaderVisibleDescriptorHeap(device_, Descriptor);
    TextureViewKey View = texture->fullView;

    TextureViewDescriptor view_descriptor;
    MTL_DXGI_FORMAT_DESC metal_format;
    hr = MTLQueryDXGIFormat(device_->GetMTLDevice(), ViewDesc.Format, metal_format);
    if (FAILED(hr))
      return hr;

    /* Changed for VMPal, 2026-10-29: a plain view of a BC texture writes its twin (cast_twin); any other mix of
     * compressed and plain is an empty view, which Metal would otherwise refuse by aborting the process. */
    Texture *target = texture.ptr();
    MTL_DXGI_FORMAT_DESC resource_format;
    if (SUCCEEDED(MTLQueryDXGIFormat(device_->GetMTLDevice(), desc_.Format, resource_format)) &&
        ((resource_format.Flag ^ metal_format.Flag) & MTL_DXGI_FORMAT_BC)) {
      if (cast_twin && !(metal_format.Flag & MTL_DXGI_FORMAT_BC) &&
          metal_format.BytesPerTexel == resource_format.BytesPerTexel) {
        target = cast_twin.ptr();
      } else {
        static std::atomic<bool> said;
        if (!said.exchange(true))
          WARN("CreateUnorderedAccessView: a ", desc_.Format, " texture viewed as ", ViewDesc.Format,
               " (compressed and plain): an empty view, said once");
        return Heap->AddUnorderedAccessView(Index, &ViewDesc);
      }
    }

    // A twin may have fewer mips than the texture (a texel is a 4x4 block): a view past them reads nothing.
    bool unviewable = false;
    auto create_view = [&](const TextureViewDescriptor &d) {
      if (target != texture.ptr() && (d.firstMiplevel + d.miplevelCount > target->miplevelCount() ||
                                      d.firstArraySlice + d.arraySize > target->arrayLength())) {
        unviewable = true;
        return target->fullView;
      }
      return target->createView(d);
    };

    view_descriptor.format = metal_format.PixelFormat;

    switch (ViewDesc.ViewDimension) {
    case D3D12_UAV_DIMENSION_TEXTURE1D: {
      view_descriptor.type = WMTTextureType2D; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = ViewDesc.Texture1D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = create_view(view_descriptor);
      break;
    }
    case D3D12_UAV_DIMENSION_TEXTURE2D: {
      view_descriptor.type = WMTTextureType2D; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = ViewDesc.Texture2D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = create_view(view_descriptor);
      break;
    }
    case D3D12_UAV_DIMENSION_TEXTURE1DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture1DArray.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture1DArray.FirstArraySlice;
      if (ViewDesc.Texture1DArray.ArraySize == ~0u)
        view_descriptor.arraySize = desc_.DepthOrArraySize - ViewDesc.Texture1DArray.FirstArraySlice;
      else
        view_descriptor.arraySize = ViewDesc.Texture1DArray.ArraySize;
      View = create_view(view_descriptor);
      break;
    }
    case D3D12_UAV_DIMENSION_TEXTURE2DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture2DArray.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture2DArray.FirstArraySlice;
      if (ViewDesc.Texture2DArray.ArraySize == ~0u)
        view_descriptor.arraySize = desc_.DepthOrArraySize - ViewDesc.Texture2DArray.FirstArraySlice;
      else
        view_descriptor.arraySize = ViewDesc.Texture2DArray.ArraySize;
      View = create_view(view_descriptor);
      break;
    }
    case D3D12_UAV_DIMENSION_TEXTURE3D: {
      view_descriptor.type = WMTTextureType3D;
      view_descriptor.firstMiplevel = ViewDesc.Texture3D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = create_view(view_descriptor);
      if (ViewDesc.Texture3D.FirstWSlice > 0) {
        ERR("3D UAV with WSlice unsupported");
      }
      break;
    }
    default:
      return E_INVALIDARG;
    }

    if (unviewable)
      return Heap->AddUnorderedAccessView(Index, &ViewDesc);
    return Heap->AddUnorderedAccessView(Index, target, View);
  };

  virtual HRESULT STDMETHODCALLTYPE
  CreateRenderTargetView(const D3D12_RENDER_TARGET_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) {
    HRESULT hr;
    D3D12_RENDER_TARGET_VIEW_DESC ViewDesc;
    if (!pDesc) {
      hr = ExtractEntireResourceViewDescription(desc_, &ViewDesc);
      if (FAILED(hr))
        return hr;
    } else {
      ViewDesc = *pDesc;
      if (ViewDesc.Format == DXGI_FORMAT_UNKNOWN)
        ViewDesc.Format = desc_.Format;
    }

    auto [Heap, Index] = GetRenderTargetHeap(device_, Descriptor);
    TextureViewKey View = texture->fullView;

    TextureViewDescriptor view_descriptor;
    MTL_DXGI_FORMAT_DESC metal_format;
    hr = MTLQueryDXGIFormat(device_->GetMTLDevice(), ViewDesc.Format, metal_format);
    if (FAILED(hr))
      return hr;

    view_descriptor.format = metal_format.PixelFormat;

    MTL_RENDER_TARGET_DESC RenderTargetDesc;
    RenderTargetDesc.DepthPlane = 0;
    RenderTargetDesc.RenderTargetArrayLength = 0;
    RenderTargetDesc.Flags = 0;

    switch (ViewDesc.ViewDimension) {
    case D3D12_RTV_DIMENSION_TEXTURE1D: {
      view_descriptor.type = WMTTextureType2D; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = ViewDesc.Texture1D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_RTV_DIMENSION_TEXTURE1DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture1DArray.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture1DArray.FirstArraySlice;
      view_descriptor.arraySize =
          ViewDesc.Texture1DArray.ArraySize == ~0u ? texture->arrayLength() : ViewDesc.Texture1DArray.ArraySize;
      RenderTargetDesc.RenderTargetArrayLength = view_descriptor.arraySize;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_RTV_DIMENSION_TEXTURE2D: {
      if (ViewDesc.Texture2D.PlaneSlice)
        IMPLEMENT_ME
      view_descriptor.type = WMTTextureType2D; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = ViewDesc.Texture2D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_RTV_DIMENSION_TEXTURE2DARRAY: {
      if (ViewDesc.Texture2DArray.PlaneSlice)
        IMPLEMENT_ME
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture2DArray.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture2DArray.FirstArraySlice;
      view_descriptor.arraySize =
          ViewDesc.Texture2DArray.ArraySize == ~0u ? texture->arrayLength() : ViewDesc.Texture2DArray.ArraySize;
      RenderTargetDesc.RenderTargetArrayLength = view_descriptor.arraySize;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_RTV_DIMENSION_TEXTURE2DMS: {
      view_descriptor.type = WMTTextureType2DMultisample; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = 0;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY: {
      view_descriptor.type = WMTTextureType2DMultisampleArray;
      view_descriptor.firstMiplevel = 0;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture2DMSArray.FirstArraySlice;
      view_descriptor.arraySize =
          ViewDesc.Texture2DMSArray.ArraySize == ~0u ? texture->arrayLength() : ViewDesc.Texture2DMSArray.ArraySize;
      RenderTargetDesc.RenderTargetArrayLength = view_descriptor.arraySize;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_RTV_DIMENSION_TEXTURE3D: {
      view_descriptor.type = WMTTextureType3D;
      view_descriptor.firstMiplevel = ViewDesc.Texture3D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      auto ArraySize = std::max<UINT16>(desc_.DepthOrArraySize >> ViewDesc.Texture3D.MipSlice, 1);
      RenderTargetDesc.DepthPlane = ViewDesc.Texture3D.FirstWSlice;
      RenderTargetDesc.RenderTargetArrayLength = ViewDesc.Texture3D.WSize == ~0u ? ArraySize : ViewDesc.Texture3D.WSize;
      View = texture->createView(view_descriptor);
      break;
    }
    default:
      return E_INVALIDARG;
    }

    RenderTargetDesc.Texture = texture.ptr();
    RenderTargetDesc.View = View;
    RenderTargetDesc.Width = std::max<uint32_t>(1u, texture->width() >> view_descriptor.firstMiplevel);
    RenderTargetDesc.Height = std::max<uint32_t>(1u, texture->height() >> view_descriptor.firstMiplevel);

    return Heap->AddRenderTarget(Index, &RenderTargetDesc);
  };

  virtual HRESULT STDMETHODCALLTYPE
  CreateDepthStencilView(const D3D12_DEPTH_STENCIL_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) {
    HRESULT hr;
    D3D12_DEPTH_STENCIL_VIEW_DESC ViewDesc;
    if (!pDesc) {
      hr = ExtractEntireResourceViewDescription(desc_, &ViewDesc);
      if (FAILED(hr))
        return hr;
    } else {
      ViewDesc = *pDesc;
      if (ViewDesc.Format == DXGI_FORMAT_UNKNOWN)
        ViewDesc.Format = desc_.Format;
    }

    auto [Heap, Index] = GetRenderTargetHeap(device_, Descriptor);
    TextureViewKey View = texture->fullView;

    TextureViewDescriptor view_descriptor;
    MTL_DXGI_FORMAT_DESC metal_format;
    hr = MTLQueryDXGIFormat(device_->GetMTLDevice(), ViewDesc.Format, metal_format);
    if (FAILED(hr))
      return hr;
    view_descriptor.format = metal_format.PixelFormat;

    MTL_RENDER_TARGET_DESC RenderTargetDesc;
    RenderTargetDesc.DepthPlane = 0;
    RenderTargetDesc.RenderTargetArrayLength = 0;
    RenderTargetDesc.Flags = ViewDesc.Flags;

    switch (ViewDesc.ViewDimension) {
    case D3D12_DSV_DIMENSION_TEXTURE1D: {
      view_descriptor.type = WMTTextureType2D; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = ViewDesc.Texture1D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_DSV_DIMENSION_TEXTURE1DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture1DArray.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture1DArray.FirstArraySlice;
      view_descriptor.arraySize =
          ViewDesc.Texture1DArray.ArraySize == ~0u ? texture->arrayLength() : ViewDesc.Texture1DArray.ArraySize;
      RenderTargetDesc.RenderTargetArrayLength = view_descriptor.arraySize;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_DSV_DIMENSION_TEXTURE2D: {
      view_descriptor.type = WMTTextureType2D; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = ViewDesc.Texture2D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_DSV_DIMENSION_TEXTURE2DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture2DArray.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture2DArray.FirstArraySlice;
      view_descriptor.arraySize =
          ViewDesc.Texture2DArray.ArraySize == ~0u ? texture->arrayLength() : ViewDesc.Texture2DArray.ArraySize;
      RenderTargetDesc.RenderTargetArrayLength = view_descriptor.arraySize;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_DSV_DIMENSION_TEXTURE2DMS: {
      view_descriptor.type = WMTTextureType2DMultisample; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = 0;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY: {
      view_descriptor.type = WMTTextureType2DMultisampleArray;
      view_descriptor.firstMiplevel = 0;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture2DMSArray.FirstArraySlice;
      view_descriptor.arraySize =
          ViewDesc.Texture2DMSArray.ArraySize == ~0u ? texture->arrayLength() : ViewDesc.Texture2DMSArray.ArraySize;
      RenderTargetDesc.RenderTargetArrayLength = view_descriptor.arraySize;
      View = texture->createView(view_descriptor);
      break;
    }
    default:
      return E_INVALIDARG;
    }

    RenderTargetDesc.Texture = texture.ptr();
    RenderTargetDesc.View = View;
    RenderTargetDesc.Width = std::max<uint32_t>(1u, texture->width() >> view_descriptor.firstMiplevel);
    RenderTargetDesc.Height = std::max<uint32_t>(1u, texture->height() >> view_descriptor.firstMiplevel);

    return Heap->AddRenderTarget(Index, &RenderTargetDesc);
  };

  virtual void STDMETHODCALLTYPE GetResourceTiling(
      UINT *TotalTileCount, D3D12_PACKED_MIP_INFO *PackedMipInfo, D3D12_TILE_SHAPE *StandardTitleShape,
      UINT *SubresourceTilingCount, UINT FirstSubresourceTiling, D3D12_SUBRESOURCE_TILING *SubresourceTilings
  ) {
    IMPLEMENT_ME
  };
};

HRESULT
CreateCommittedTexture(
    MTLD3D12Device *pDevice, const D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS HeapFlags,
    const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE *OptimizedClearValue,
    REFIID riid, void **ppResource
) {
  auto texture = Com(new MTLD3D12Texture(pDevice));
  HRESULT hr = texture->Initialize(pHeapProps, HeapFlags, pDesc, InitialState, nullptr, 0);
  if (FAILED(hr))
    return hr;
  if (!ppResource)
    return S_FALSE;
  return texture->QueryInterface(riid, ppResource);
}

#ifndef _WIN32
HRESULT
OpenSharedTexture(MTLD3D12Device *pDevice, const void *pDescriptor, REFIID riid, void **ppResource) {
  auto pod = (const dxn_shared_texture *)pDescriptor;
  if (!dxn_shared_check(pod, DXN_SHARED_TEXTURE_MAGIC, sizeof(*pod)))
    return E_INVALIDARG;
  auto texture = Com(new MTLD3D12Texture(pDevice));
  HRESULT hr = texture->InitializeShared(*pod);
  if (FAILED(hr))
    return hr;
  if (!ppResource)
    return S_FALSE;
  return texture->QueryInterface(riid, ppResource);
}
#endif

HRESULT
CreatePlacedTexture(
    MTLD3D12Device *pDevice, MTLD3D12Heap *pHeap, UINT64 HeapOffset, const D3D12_RESOURCE_DESC *pDesc,
    D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE *OptimizedClearValue, REFIID riid, void **ppResource
) {
  auto texture = Com(new MTLD3D12Texture(pDevice));
  D3D12_HEAP_DESC heap_desc = pHeap->GetDesc();

  if (pDesc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
    if (heap_desc.Flags & D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES)
      return E_INVALIDARG;
  } else {
    if (heap_desc.Flags & D3D12_HEAP_FLAG_DENY_NON_RT_DS_TEXTURES)
      return E_INVALIDARG;
  }

  /* A heap imported from shared memory has no Metal heap to place a texture on. The CPU reaches a texture there only
   * through Write/ReadFromSubresource, so it gets memory of its own; only aliasing with the heap's buffers is lost. */
  if (pHeap->external_fd >= 0) {
    WARN("CreatePlacedResource: texture on a heap imported from shared memory gets memory of its own");
    pHeap = nullptr;
    HeapOffset = 0;
  }

  HRESULT hr = texture->Initialize(&heap_desc.Properties, heap_desc.Flags, pDesc, InitialState, pHeap, HeapOffset);
  if (FAILED(hr))
    return hr;
  if (!ppResource)
    return S_FALSE;
  return texture->QueryInterface(riid, ppResource);
}

} // namespace dxmt