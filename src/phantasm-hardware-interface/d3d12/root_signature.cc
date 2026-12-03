#include "root_signature.hh"

#include <phantasm-hardware-interface/common/log.hh>
#include <phantasm-hardware-interface/limits.hh>

#include <phantasm-hardware-interface/d3d12/common/native_enum.hh>
#include <phantasm-hardware-interface/d3d12/common/verify.hh>

ID3D12RootSignature* phi::d3d12::create_root_signature(ID3D12Device& device,
                                                       cc::span<const CD3DX12_ROOT_PARAMETER> root_params,
                                                       cc::span<const CD3DX12_STATIC_SAMPLER_DESC> samplers,
                                                       root_signature_type type,
                                                       bool bEnableResourceHeap,
                                                       bool bEnableSamplerHeap)
{
    CD3DX12_ROOT_SIGNATURE_DESC desc = {};
    desc.pParameters = root_params.empty() ? nullptr : root_params.data();
    desc.NumParameters = UINT(root_params.size());
    desc.pStaticSamplers = samplers.empty() ? nullptr : samplers.data();
    desc.NumStaticSamplers = UINT(samplers.size());

    if (type == root_signature_type::graphics)
    {
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT | D3D12_ROOT_SIGNATURE_FLAG_DENY_AMPLIFICATION_SHADER_ROOT_ACCESS
                     | D3D12_ROOT_SIGNATURE_FLAG_DENY_MESH_SHADER_ROOT_ACCESS;
    }
    else if (type == root_signature_type::compute)
    {
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS | D3D12_ROOT_SIGNATURE_FLAG_DENY_PIXEL_SHADER_ROOT_ACCESS
                     | D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS | D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS
                     | D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS | D3D12_ROOT_SIGNATURE_FLAG_DENY_AMPLIFICATION_SHADER_ROOT_ACCESS
                     | D3D12_ROOT_SIGNATURE_FLAG_DENY_MESH_SHADER_ROOT_ACCESS;
    }
    else if (type == root_signature_type::raytrace_local)
    {
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_LOCAL_ROOT_SIGNATURE;
    }
    else if (type == root_signature_type::raytrace_global)
    {
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    }
    else if (type == root_signature_type::mesh)
    {
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_DENY_HULL_SHADER_ROOT_ACCESS | D3D12_ROOT_SIGNATURE_FLAG_DENY_VERTEX_SHADER_ROOT_ACCESS
                     | D3D12_ROOT_SIGNATURE_FLAG_DENY_DOMAIN_SHADER_ROOT_ACCESS | D3D12_ROOT_SIGNATURE_FLAG_DENY_GEOMETRY_SHADER_ROOT_ACCESS;
    }
    else
    {
        desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
        CC_ASSERT(false && "invalid root signature type");
    }

#if D3D12_SDK_VERSION >= 612
    if (bEnableResourceHeap)
    {
        desc.Flags |= D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED;
    }
    if (bEnableSamplerHeap)
    {
        desc.Flags |= D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;
    }
#else
    if (bEnableResourceHeap || bEnableSamplerHeap)
    {
        PHI_LOG_ERROR("root signature requested direct ResourceDescriptorHeap indexing, but SDK version is below 612");
    }
#endif

    shared_com_ptr<ID3DBlob> serialized_root_sig;
    shared_com_ptr<ID3DBlob> error_blob;
    auto const serialize_hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1_0, serialized_root_sig.override(), error_blob.override());
    if (serialize_hr == E_INVALIDARG)
    {
        PHI_LOG_ERROR("root signature serialization failed:\n{}", static_cast<char*>(error_blob->GetBufferPointer()));
    }
    PHI_D3D12_ASSERT_FULL(serialize_hr, &device);


    ID3D12RootSignature* res;
    PHI_D3D12_VERIFY_FULL(
        device.CreateRootSignature(0, serialized_root_sig->GetBufferPointer(), serialized_root_sig->GetBufferSize(), IID_PPV_ARGS(&res)), &device);
    return res;
}

phi::d3d12::shader_argument_map phi::d3d12::detail::root_signature_params::add_shader_argument_shape(const phi::arg::shader_arg_shape& shape,
                                                                                                     bool add_fixed_root_constants,
                                                                                                     uint32_t num_overlapped_srv_ranges,
                                                                                                     uint32_t num_overlapped_uav_ranges,
                                                                                                     uint32_t num_overlapped_sampler_ranges)
{
    CC_ASSERT(num_overlapped_srv_ranges > 0 && num_overlapped_uav_ranges > 0 && "invalid amount of overlapped SRV/UAV ranges");

    shader_argument_map res_map;
    auto const argument_visibility = D3D12_SHADER_VISIBILITY_ALL; // NOTE: Eventually arguments could be constrained to stages

    // create root constants first
    if (add_fixed_root_constants)
    {
        CD3DX12_ROOT_PARAMETER& root_consts = root_params.emplace_back();

        static_assert(limits::max_root_constant_bytes % sizeof(DWORD32) == 0, "root constant size not divisible by dword32 size");
        root_consts.InitAsConstants(limits::max_root_constant_bytes / sizeof(DWORD32), 1, _space, argument_visibility);

        res_map.root_const_param = uint32_t(root_params.size() - 1);
    }
    else
    {
        res_map.root_const_param = uint32_t(-1);
    }

    // create root descriptor to CBV
    if (shape.has_cbv)
    {
        CD3DX12_ROOT_PARAMETER& root_cbv = root_params.emplace_back();
        root_cbv.InitAsConstantBufferView(0, _space, argument_visibility);
        res_map.cbv_param = uint32_t(root_params.size() - 1);
    }
    else
    {
        res_map.cbv_param = uint32_t(-1);
    }

    // create descriptor table for SRVs and UAVs
    if (shape.num_srvs + shape.num_uavs > 0)
    {
        auto const desc_range_start = _desc_ranges.size();

        if (shape.num_srvs > 0)
        {
            uint32_t baseRegisterT = 0;

            for (auto i = 0u; i < num_overlapped_srv_ranges; ++i)
            {
                _desc_ranges.emplace_back();
                _desc_ranges.back().Init(D3D12_DESCRIPTOR_RANGE_TYPE_SRV, shape.num_srvs, baseRegisterT, _space, 0);

                baseRegisterT += shape.num_srvs;
            }
        }

        if (shape.num_uavs > 0)
        {
            uint32_t baseRegisterU = 0;

            for (auto i = 0u; i < num_overlapped_uav_ranges; ++i)
            {
                _desc_ranges.emplace_back();
                _desc_ranges.back().Init(D3D12_DESCRIPTOR_RANGE_TYPE_UAV, shape.num_uavs, baseRegisterU, _space, shape.num_srvs);

                baseRegisterU += shape.num_uavs;
            }
        }

        auto const desc_range_end = _desc_ranges.size();

        CD3DX12_ROOT_PARAMETER& desc_table = root_params.emplace_back();
        desc_table.InitAsDescriptorTable(UINT(desc_range_end - desc_range_start), _desc_ranges.data() + desc_range_start, argument_visibility);
        res_map.srv_uav_table_param = uint32_t(root_params.size() - 1);
    }
    else
    {
        res_map.srv_uav_table_param = uint32_t(-1);
    }

    if (shape.num_samplers > 0)
    {
        auto const desc_range_start = _desc_ranges.size();

        for (auto i = 0u; i < num_overlapped_sampler_ranges; ++i)
        {
            _desc_ranges.emplace_back();
            _desc_ranges.back().Init(D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER, shape.num_samplers, 0, _space, 0);
        }

        auto const desc_range_end = _desc_ranges.size();

        CD3DX12_ROOT_PARAMETER& desc_table = root_params.emplace_back();
        desc_table.InitAsDescriptorTable(UINT(desc_range_end - desc_range_start), _desc_ranges.data() + desc_range_start, argument_visibility);
        res_map.sampler_table_param = uint32_t(root_params.size() - 1);
    }
    else
    {
        res_map.sampler_table_param = uint32_t(-1);
    }

    ++_space;
    return res_map;
}

void phi::d3d12::detail::root_signature_params::add_static_sampler(const sampler_config& config)
{
    CC_ASSERT(config.compare_func == sampler_compare_func::disabled
              || config.reduction_mode == sampler_reduction_mode::default_avg && "samplers cant reduce and compare at once");

    CD3DX12_STATIC_SAMPLER_DESC& sampler = samplers.emplace_back();
    sampler.Init(static_cast<UINT>(samplers.size() - 1),                                                                       //
                 util::to_native(config.filter, config.compare_func != sampler_compare_func::disabled, config.reduction_mode), //
                 util::to_native(config.address_u),                                                                            //
                 util::to_native(config.address_v),                                                                            //
                 util::to_native(config.address_w),                                                                            //
                 config.lod_bias,                                                                                              //
                 config.max_anisotropy,                                                                                        //
                 util::to_native(config.compare_func),                                                                         //
                 util::to_native(config.border_color),                                                                         //
                 config.min_lod,                                                                                               //
                 config.max_lod,                                                                                               //
                 D3D12_SHADER_VISIBILITY_ALL,                                                                                  //
                 0                                                                                                             // space 0
    );
}

void phi::d3d12::initialize_root_signature(root_signature* pOutRootSignature, ID3D12Device* pDevice, arg::root_signature_description const& desc, root_signature_type type)
{
    CC_ASSERT(pOutRootSignature && pDevice);

    detail::root_signature_params parameters;

    for (auto i = 0u; i < desc.shader_arg_shapes.size(); ++i)
    {
        auto const& arg_shape = desc.shader_arg_shapes[i];
        auto const add_rconsts = desc.has_root_constants && i == 0;

        uint32_t num_overlapped_srv_ranges = i == 0 ? desc.num_overlapped_space0_srv_ranges : 1;
        uint32_t num_overlapped_uav_ranges = i == 0 ? desc.num_overlapped_space0_uav_ranges : 1;
        uint32_t num_overlapped_sampler_ranges = i == 0 ? desc.num_overlapped_space0_sampler_ranges : 1;

        pOutRootSignature->argument_maps.push_back(parameters.add_shader_argument_shape(arg_shape, add_rconsts, num_overlapped_srv_ranges,
                                                                                        num_overlapped_uav_ranges, num_overlapped_sampler_ranges));
    }

    if (desc.shader_arg_shapes.empty() && desc.has_root_constants)
    {
        // create single argument with only root constants
        pOutRootSignature->argument_maps.push_back(parameters.add_shader_argument_shape({}, true, 1, 1, 1));
    }

    pOutRootSignature->raw_root_sig = create_root_signature(*pDevice, parameters.root_params, parameters.samplers, type,
                                                            desc.has_resource_descriptor_heap(), desc.has_sampler_descriptor_heap());
}

ID3D12CommandSignature* phi::d3d12::createCommandSignatureForDraw(ID3D12Device* pDevice)
{
    static_assert(sizeof(D3D12_DRAW_ARGUMENTS) == sizeof(gpu_indirect_command_draw), "gpu argument type compiles to incorrect size");

    D3D12_INDIRECT_ARGUMENT_DESC indirect_arg = {};
    indirect_arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW;

    D3D12_COMMAND_SIGNATURE_DESC desc = {};
    desc.NumArgumentDescs = 1;
    desc.pArgumentDescs = &indirect_arg;
    desc.ByteStride = sizeof(gpu_indirect_command_draw);
    desc.NodeMask = 0;

    ID3D12CommandSignature* pComSig = nullptr;
    PHI_D3D12_VERIFY(pDevice->CreateCommandSignature(&desc, nullptr, IID_PPV_ARGS(&pComSig)));
    return pComSig;
}


ID3D12CommandSignature* phi::d3d12::createCommandSignatureForDrawIndexed(ID3D12Device* pDevice)
{
    static_assert(sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) == sizeof(gpu_indirect_command_draw_indexed), "gpu argument type compiles to incorrect "
                                                                                                     "size");

    D3D12_INDIRECT_ARGUMENT_DESC indirect_arg = {};
    indirect_arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;

    D3D12_COMMAND_SIGNATURE_DESC desc = {};
    desc.NumArgumentDescs = 1;
    desc.pArgumentDescs = &indirect_arg;
    desc.ByteStride = sizeof(gpu_indirect_command_draw_indexed);
    desc.NodeMask = 0;

    ID3D12CommandSignature* pComSig = nullptr;
    PHI_D3D12_VERIFY(pDevice->CreateCommandSignature(&desc, nullptr, IID_PPV_ARGS(&pComSig)));
    return pComSig;
}

ID3D12CommandSignature* phi::d3d12::createCommandSignatureForDispatch(ID3D12Device* pDevice)
{
    static_assert(sizeof(D3D12_DISPATCH_ARGUMENTS) == sizeof(gpu_indirect_command_dispatch), "gpu argument type compiles to incorrect size");

    D3D12_INDIRECT_ARGUMENT_DESC indirect_arg = {};
    indirect_arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;

    D3D12_COMMAND_SIGNATURE_DESC desc = {};
    desc.NumArgumentDescs = 1;
    desc.pArgumentDescs = &indirect_arg;
    desc.ByteStride = sizeof(gpu_indirect_command_dispatch);
    desc.NodeMask = 0;

    ID3D12CommandSignature* pComSig = nullptr;
    PHI_D3D12_VERIFY(pDevice->CreateCommandSignature(&desc, nullptr, IID_PPV_ARGS(&pComSig)));
    return pComSig;
}

ID3D12CommandSignature* phi::d3d12::createCommandSignatureForDispatchMesh(ID3D12Device* pDevice)
{
    static_assert(sizeof(D3D12_DISPATCH_MESH_ARGUMENTS) == sizeof(gpu_indirect_command_dispatch), "gpu argument type compiles to incorrect size");

    D3D12_INDIRECT_ARGUMENT_DESC indirect_arg = {};
    indirect_arg.Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;

    D3D12_COMMAND_SIGNATURE_DESC desc = {};
    desc.NumArgumentDescs = 1;
    desc.pArgumentDescs = &indirect_arg;
    desc.ByteStride = sizeof(gpu_indirect_command_dispatch);
    desc.NodeMask = 0;

    ID3D12CommandSignature* pComSig = nullptr;
    PHI_D3D12_VERIFY(pDevice->CreateCommandSignature(&desc, nullptr, IID_PPV_ARGS(&pComSig)));
    return pComSig;
}

ID3D12CommandSignature* phi::d3d12::createCommandSignatureForDrawIndexedWithID(ID3D12Device* pDevice, ID3D12RootSignature* pRootSig)
{
    static_assert(sizeof(D3D12_DRAW_INDEXED_ARGUMENTS) + 4u == sizeof(gpu_indirect_command_draw_indexed_with_id), "gpu argument type compiles to "
                                                                                                                  "incorrect size");

    D3D12_INDIRECT_ARGUMENT_DESC indirect_args[2] = {};

    indirect_args[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
    indirect_args[0].Constant.DestOffsetIn32BitValues = 0;
    indirect_args[0].Constant.Num32BitValuesToSet = 1;
    indirect_args[0].Constant.RootParameterIndex = 0; // root constants are always in (graphics) root signature parameter 0 (if present)

    indirect_args[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED;

    D3D12_COMMAND_SIGNATURE_DESC desc = {};
    desc.NumArgumentDescs = CC_COUNTOF(indirect_args);
    desc.pArgumentDescs = indirect_args;
    desc.ByteStride = sizeof(gpu_indirect_command_draw_indexed_with_id);
    desc.NodeMask = 0;

    ID3D12CommandSignature* pComSig = nullptr;
    PHI_D3D12_VERIFY(pDevice->CreateCommandSignature(&desc, pRootSig, IID_PPV_ARGS(&pComSig)));
    return pComSig;
}

ID3D12CommandSignature* phi::d3d12::createCommandSignatureForDispatchMeshWithID(ID3D12Device* pDevice, ID3D12RootSignature* pRootSig)
{
    static_assert(sizeof(D3D12_DISPATCH_MESH_ARGUMENTS) + 4u == sizeof(gpu_indirect_command_dispatch_with_id), "gpu argument type compiles to "
                                                                                                               "incorrect size");

    D3D12_INDIRECT_ARGUMENT_DESC indirect_args[2] = {};

    indirect_args[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
    indirect_args[0].Constant.DestOffsetIn32BitValues = 0;
    indirect_args[0].Constant.Num32BitValuesToSet = 1;
    indirect_args[0].Constant.RootParameterIndex = 0; // root constants are always in (graphics) root signature parameter 0 (if present)

    indirect_args[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH_MESH;

    D3D12_COMMAND_SIGNATURE_DESC desc = {};
    desc.NumArgumentDescs = CC_COUNTOF(indirect_args);
    desc.pArgumentDescs = indirect_args;
    desc.ByteStride = sizeof(gpu_indirect_command_dispatch_with_id);
    desc.NodeMask = 0;

    ID3D12CommandSignature* pComSig = nullptr;
    PHI_D3D12_VERIFY(pDevice->CreateCommandSignature(&desc, pRootSig, IID_PPV_ARGS(&pComSig)));
    return pComSig;
}

ID3D12CommandSignature* phi::d3d12::createCommandSignatureForDispatchComputeWithID(ID3D12Device* pDevice, ID3D12RootSignature* pRootSig)
{
    static_assert(sizeof(D3D12_DISPATCH_ARGUMENTS) + 4u == sizeof(gpu_indirect_command_dispatch_with_id), "gpu argument type compiles to "
                                                                                                          "incorrect size");

    D3D12_INDIRECT_ARGUMENT_DESC indirect_args[2] = {};

    indirect_args[0].Type = D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT;
    indirect_args[0].Constant.DestOffsetIn32BitValues = 0;
    indirect_args[0].Constant.Num32BitValuesToSet = 1;
    indirect_args[0].Constant.RootParameterIndex = 0; // root constants are always in (graphics) root signature parameter 0 (if present)

    indirect_args[1].Type = D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;

    D3D12_COMMAND_SIGNATURE_DESC desc = {};
    desc.NumArgumentDescs = CC_COUNTOF(indirect_args);
    desc.pArgumentDescs = indirect_args;
    desc.ByteStride = sizeof(gpu_indirect_command_dispatch_with_id);
    desc.NodeMask = 0;

    ID3D12CommandSignature* pComSig = nullptr;
    PHI_D3D12_VERIFY(pDevice->CreateCommandSignature(&desc, pRootSig, IID_PPV_ARGS(&pComSig)));
    return pComSig;
}
