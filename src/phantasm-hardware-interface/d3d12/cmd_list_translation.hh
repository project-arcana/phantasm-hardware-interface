#pragma once

#include <clean-core/capped_vector.hh>
#include <clean-core/span.hh>

#include <phantasm-hardware-interface/commands.hh>

#include <phantasm-hardware-interface/d3d12/fwd.hh>
#include <phantasm-hardware-interface/d3d12/pools/linear_descriptor_allocator.hh>

#ifdef PHI_HAS_OPTICK
namespace Optick
{
struct EventData;
struct GPUContext;
} // namespace Optick
#endif

namespace phi::d3d12
{
struct TranslatorLocals
{
    void initialize(ID3D12Device& device);
    void destroy();

    CPUDescriptorLinearAllocator lin_alloc_rtvs;
    CPUDescriptorLinearAllocator lin_alloc_dsvs;
};

struct TranslatorContext
{
    void initialize(ID3D12Device* device, ShaderViewPool* sv_pool, ResourcePool* resource_pool, PipelineStateObjectPool* pso_pool, AccelStructPool* as_pool, QueryPool* query_pool);

    ID3D12Device* device = nullptr;
    ShaderViewPool* pool_shader_views = nullptr;
    ResourcePool* pool_resources = nullptr;
    PipelineStateObjectPool* pool_pipeline_states = nullptr;
    AccelStructPool* pool_accel_structs = nullptr;
    QueryPool* pool_queries = nullptr;
};

/// responsible for filling command lists
struct CommandListTranslator
{
    void initialize(TranslatorContext const* pContext, TranslatorLocals* pLocals);

    void beginTranslation(ID3D12GraphicsCommandList_Spec* list, queue_type type, incomplete_state_cache* state_cache, cmd::set_global_profile_scope const* pOptGlobalProfile = nullptr);

    void endTranslation(bool bDoClose);

    void execute(cmd::begin_render_pass const& begin_rp);

    void execute(cmd::draw const& draw);

    void execute(cmd::draw_indirect const& draw_indirect);

    void execute(cmd::dispatch const& dispatch);

    void execute(cmd::dispatch_indirect const& dispatch_indirect);

    void execute(cmd::dispatch_mesh const& dispatch);

    void execute(cmd::dispatch_mesh_indirect const& dispatch);

    void execute(cmd::end_render_pass const& end_rp);

    void execute(cmd::transition_resources const& transition_res);

    void execute(cmd::transition_image_slices const& transition_images);

    void execute(cmd::barrier_uav const& barrier);

    void execute(cmd::copy_buffer const& copy_buf);

    void execute(cmd::copy_texture const& copy_text);

    void execute(cmd::copy_buffer_to_texture const& copy_text);

    void execute(cmd::copy_texture_to_buffer const& copy_text);

    void execute(cmd::resolve_texture const& resolve);

    void execute(cmd::write_timestamp const& timestamp);

    void execute(cmd::resolve_queries const& resolve);

    void execute(cmd::begin_debug_label const& label);

    void execute(cmd::end_debug_label const&);

    void execute(cmd::begin_profile_scope const& scope);

    void execute(cmd::end_profile_scope const&);

    void execute(cmd::update_bottom_level const& blas_update);

    void execute(cmd::update_bottom_level_in_buffer const& blas_update);

    void execute(cmd::update_top_level const& tlas_update);

    void execute(cmd::dispatch_rays const& dispatch_rays);

    void execute(cmd::clear_textures const& clear_tex);

    void execute(cmd::code_location_marker const& marker);

    void execute(cmd::set_global_profile_scope const&);

private:
    // binds shader arguments to "Graphics"
    // returns true if the root signature has root constants
    bool bind_graphics_shader_args(root_signature const& root_sig, cc::span<shader_argument const> sp_arguments, void const* p_root_consts, size_t num_dwords_root_consts);

    // binds shader arguments to "Compute"
    // returns true if the root signature has root constants
    bool bind_compute_shader_args(root_signature const& root_sig, cc::span<shader_argument const> sp_arguments, void const* p_root_consts, size_t num_dwords_root_consts);

    void bind_vertex_buffers(handle::resource const vertex_buffers[limits::max_vertex_buffers]);

private:
    friend class CmdlistTranslatorPool;

    // global context
    TranslatorContext const* _context = nullptr;

    // locals to this translator instance
    TranslatorLocals* _thread_local = nullptr;

    // non-owning dynamic
    incomplete_state_cache* _state_cache = nullptr;
    ID3D12GraphicsCommandList_Spec* _cmd_list = nullptr;
    queue_type _current_queue_type = queue_type::direct;

    // dynamic state
    struct
    {
        handle::pipeline_state pipeline_state = handle::null_pipeline_state;
        handle::resource index_buffer = handle::null_resource;
        uint64_t vertex_buffer_hash = uint64_t(-1);

        ID3D12RootSignature* raw_root_sig = nullptr;

        struct shader_arg_info
        {
            handle::shader_view sv = handle::null_shader_view;
            handle::resource cbv = handle::null_resource;
            unsigned cbv_offset = 0;

            void reset()
            {
                sv = handle::null_shader_view;
                cbv = handle::null_resource;
                cbv_offset = 0;
            }

            /// returns true if the argument is different from the currently bound one
            [[nodiscard]] bool update_shader_view(handle::shader_view new_sv)
            {
                if (sv != new_sv)
                {
                    sv = new_sv;
                    return true;
                }
                return false;
            }

            /// returns true if the argument is different from the currently bound one
            [[nodiscard]] bool update_cbv(handle::resource new_cbv, unsigned new_offset)
            {
                if (cbv_offset != new_offset || cbv != new_cbv)
                {
                    cbv_offset = new_offset;
                    cbv = new_cbv;
                    return true;
                }
                return false;
            }
        };

        shader_arg_info shader_args[limits::max_shader_arguments];

        void reset()
        {
            pipeline_state = handle::null_pipeline_state;
            index_buffer = handle::null_resource;
            vertex_buffer_hash = uint64_t(-1);

            set_root_sig(nullptr);
        }

        void set_root_sig(ID3D12RootSignature* raw)
        {
            // A new root signature invalidates bound shader arguments
            for (auto& sa : shader_args)
                sa.reset();

            raw_root_sig = raw;
        }

        /// returns true if the argument is different from the currently bound one
        [[nodiscard]] bool update_root_sig(ID3D12RootSignature* raw)
        {
            if (raw_root_sig != raw)
            {
                set_root_sig(raw);
                return true;
            }
            return false;
        }

        [[nodiscard]] bool update_pso(handle::pipeline_state new_pso)
        {
            if (pipeline_state != new_pso)
            {
                pipeline_state = new_pso;
                return true;
            }
            return false;
        }

    } _bound = {};

    // debug state - cmd::code_location_marker
    struct
    {
        char const* function;
        char const* file;
        int line;

        void reset()
        {
            function = "NONE";
            file = "NONE";
            line = 0;
        }

    } _last_code_location = {};

// debug state - current Optick GPU Event
#ifdef PHI_HAS_OPTICK
    struct OptickGPUContextFwd
    {
        void* cmdBuffer;
        uint32_t queue;
        int node;
    };

    OptickGPUContextFwd _prev_optick_gpu_context = {};
    Optick::EventData* _global_optick_event = nullptr;
    cc::capped_vector<Optick::EventData*, 8> _current_optick_event_stack;
    int32_t _num_optick_event_overflow = 0;
#endif
};

} // namespace phi::d3d12
