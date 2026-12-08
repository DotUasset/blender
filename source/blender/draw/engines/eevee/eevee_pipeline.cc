/* SPDX-FileCopyrightText: 2021 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup eevee
 *
 * Shading passes contain draw-calls specific to shading pipelines.
 * They are to be shared across views.
 * This file is only for shading passes. Other passes are declared in their own module.
 */

#include <algorithm>
#include <cstring>
#include <limits>

#include "BLI_bounds.hh"
#include "BLI_math_matrix.hh"
#include "BLI_math_vector.hh"
#include "GPU_capabilities.hh"

#include "BKE_material.hh"
#include "BKE_object.hh"

#include "DEG_depsgraph_query.hh"

#include "eevee_instance.hh"
#include "eevee_material.hh"
#include "eevee_pipeline.hh"
#include "eevee_shadow.hh"

#include "GPU_debug.hh"

#include "draw_common.hh"

namespace blender::eevee {

/* -------------------------------------------------------------------- */
/** \name World Pipeline
 *
 * Used to draw background.
 * \{ */

void BackgroundPipeline::sync(GPUMaterial *gpumat,
                              const float background_opacity,
                              const float background_blur)
{
  Manager &manager = *inst_.manager;
  RenderBuffers &rbufs = inst_.render_buffers;

  clear_ps_.init();
  clear_ps_.state_set(DRW_STATE_WRITE_COLOR);
  clear_ps_.shader_set(inst_.shaders.static_shader_get(RENDERPASS_CLEAR));
  /* RenderPasses & AOVs. Cleared by background (even if bad practice). */
  clear_ps_.bind_image("rp_color_img", &rbufs.rp_color_tx);
  clear_ps_.bind_image("rp_value_img", &rbufs.rp_value_tx);
  clear_ps_.bind_image("rp_cryptomatte_img", &rbufs.cryptomatte_tx);
  /* Required by validation layers. */
  clear_ps_.bind_resources(inst_.cryptomatte);
  clear_ps_.bind_resources(inst_.uniform_data);
  clear_ps_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  /* To allow opaque pass rendering over it. */
  clear_ps_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);

  background_opacity_ = background_opacity;

  auto sync_world_pass = [&](PassSimple &ps, DRWState state, float opacity_fade) {
    ps.init();
    ps.state_set(state | DRW_STATE_CLIP_CONTROL_UNIT_RANGE | DRW_STATE_DEPTH_EQUAL);
    ps.material_set(manager, gpumat, false, inst_.anisotropic_filtering);
    ps.push_constant("world_opacity_fade", opacity_fade);
    ps.push_constant("world_background_blur", square_f(background_blur));
    SphereProbeData &world_data = *static_cast<SphereProbeData *>(
        &inst_.light_probes.world_sphere_);
    ps.push_constant("world_coord_packed", reinterpret_cast<int4 *>(&world_data.atlas_coord));
    ps.bind_texture("utility_tx", inst_.pipelines.utility_tx);
    /* RenderPasses & AOVs. */
    ps.bind_image("rp_color_img", &rbufs.rp_color_tx);
    ps.bind_image("rp_value_img", &rbufs.rp_value_tx);
    ps.bind_image("rp_cryptomatte_img", &rbufs.cryptomatte_tx);
    /* Required by validation layers. */
    ps.bind_resources(inst_.cryptomatte);
    ps.bind_resources(inst_.uniform_data);
    ps.bind_resources(inst_.sampling);
    ps.bind_resources(inst_.sphere_probes);
    ps.bind_resources(inst_.volume_probes);
    ps.draw_procedural(GPU_PRIM_TRIS, 1, 3);
    /* To allow opaque pass rendering over it. */
    ps.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);
  };

  sync_world_pass(world_ps_, DRW_STATE_WRITE_COLOR, background_opacity);

  /* The world is faded out of the combined buffer by the film transparency or the look-dev world
   * opacity. Blended materials sampling the scene (Scene Color node) still need to see it. This
   * pass adds back the faded out part (premultiplied add, hence `1 - opacity`) on top of a copy of
   * the combined buffer. The render-pass and AOV outputs written by the world shader are
   * independent of the fade, so writing them a second time is harmless. */
  sync_world_pass(world_scene_color_ps_,
                  DRW_STATE_WRITE_COLOR | DRW_STATE_BLEND_ADD_FULL,
                  1.0f - background_opacity);
}

void BackgroundPipeline::clear(View &view)
{
  inst_.manager->submit(clear_ps_, view);
}

void BackgroundPipeline::render(View &view, Framebuffer &combined_fb)
{
  GPU_framebuffer_bind(combined_fb);
  inst_.manager->submit(world_ps_, view);
}

bool BackgroundPipeline::is_world_faded() const
{
  return background_opacity_ < 1.0f;
}

void BackgroundPipeline::render_faded_part(View &view, Framebuffer &scene_color_fb)
{
  GPU_framebuffer_bind(scene_color_fb);
  inst_.manager->submit(world_scene_color_ps_, view);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name World Probe Pipeline
 * \{ */

void WorldPipeline::sync(GPUMaterial *gpumat)
{
  const int2 extent(1);
  constexpr eGPUTextureUsage usage = GPU_TEXTURE_USAGE_SHADER_WRITE |
                                     GPU_TEXTURE_USAGE_SHADER_READ;
  dummy_cryptomatte_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_32_32_32_32, extent, usage);
  dummy_renderpass_tx_.ensure_2d(gpu::TextureFormat::SFLOAT_16_16_16_16, extent, usage);
  dummy_aov_color_tx_.ensure_2d_array(gpu::TextureFormat::SFLOAT_16_16_16_16, extent, 1, usage);
  dummy_aov_value_tx_.ensure_2d_array(gpu::TextureFormat::SFLOAT_16, extent, 1, usage);

  PassSimple &pass = cubemap_face_ps_;
  pass.init();
  pass.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_DEPTH_ALWAYS);

  Manager &manager = *inst_.manager;
  pass.material_set(manager, gpumat, false, inst_.anisotropic_filtering);
  pass.push_constant("world_opacity_fade", 1.0f);
  pass.push_constant("world_background_blur", 0.0f);
  pass.push_constant("world_coord_packed", int4(0.0f));
  pass.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
  pass.bind_image("rp_normal_img", dummy_renderpass_tx_);
  pass.bind_image("rp_light_img", dummy_renderpass_tx_);
  pass.bind_image("rp_diffuse_color_img", dummy_renderpass_tx_);
  pass.bind_image("rp_specular_color_img", dummy_renderpass_tx_);
  pass.bind_image("rp_emission_img", dummy_renderpass_tx_);
  pass.bind_image("rp_cryptomatte_img", dummy_cryptomatte_tx_);
  pass.bind_image("rp_color_img", dummy_aov_color_tx_);
  pass.bind_image("rp_value_img", dummy_aov_value_tx_);
  pass.bind_image("aov_color_img", dummy_aov_color_tx_);
  pass.bind_image("aov_value_img", dummy_aov_value_tx_);
  pass.bind_ssbo("aov_buf", &inst_.film.aovs_info);
  /* Required by validation layers. */
  pass.bind_resources(inst_.cryptomatte);
  pass.bind_resources(inst_.uniform_data);
  pass.bind_resources(inst_.sampling);
  pass.bind_resources(inst_.sphere_probes);
  pass.bind_resources(inst_.volume_probes);
  pass.draw_procedural(GPU_PRIM_TRIS, 1, 3);

  /* Split the rendering of the world in two passes. */
  use_lightpath_node_ = GPU_material_flag_get(gpumat, GPU_MATFLAG_IS_DIFFUSE_OR_GLOSSY_RAY_FLAG);
}

void WorldPipeline::render(View &view)
{
  inst_.manager->submit(cubemap_face_ps_, view);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name World Volume Pipeline
 *
 * \{ */

void WorldVolumePipeline::sync(GPUMaterial *gpumat)
{
  is_valid_ = (gpumat != nullptr) && (GPU_material_status(gpumat) == GPU_MAT_SUCCESS) &&
              GPU_material_has_volume_output(gpumat);
  if (!is_valid_) {
    /* Skip if the material has not compiled yet. */
    return;
  }

  world_ps_.init();
  world_ps_.state_set(DRW_STATE_WRITE_COLOR);
  world_ps_.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
  world_ps_.bind_resources(inst_.uniform_data);
  world_ps_.bind_resources(inst_.volume.properties);
  world_ps_.bind_resources(inst_.sampling);

  world_ps_.material_set(*inst_.manager, gpumat, false, inst_.anisotropic_filtering);
  /* Bind correct dummy texture for attributes defaults. */
  PassSimple::Sub *sub = volume_sub_pass(world_ps_, nullptr, nullptr, gpumat);

  is_valid_ = (sub != nullptr);
  if (is_valid_) {
    world_ps_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
    /* Sync with object property pass. */
    world_ps_.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);
  }
}

void WorldVolumePipeline::render(View &view)
{
  if (!is_valid_) {
    /* Clear the properties buffer instead of rendering if there is no valid shader. */
    inst_.volume.prop_scattering_tx_.clear(float4(0.0f));
    inst_.volume.prop_extinction_tx_.clear(float4(0.0f));
    inst_.volume.prop_emission_tx_.clear(float4(0.0f));
    inst_.volume.prop_phase_tx_.clear(float4(0.0f));
    inst_.volume.prop_phase_weight_tx_.clear(float4(0.0f));
    return;
  }

  inst_.manager->submit(world_ps_, view);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Scene Post Process Pipeline
 *
 * \{ */

void PostProcessPipeline::sync()
{
  volumes_.clear();
  post_process_source_tx_ = nullptr;
  post_process_depth_source_tx_ = nullptr;

  depth_copy_ps_.init();
  depth_copy_ps_.texture_copy(&post_process_depth_source_tx_, &post_process_depth_tx_);

  /* The scene material is an implicit, lowest-priority unbound volume. */
  volume_add(nullptr);
}

void PostProcessPipeline::volume_add(Object *object)
{
  blender::Material *material = object ? BKE_object_material_get_eval(object, 1) :
                                         DEG_get_evaluated(
                                             inst_.depsgraph,
                                             inst_.scene->eevee.post_process_material);
  if (material == nullptr || material->nodetree == nullptr) {
    return;
  }

  /* We can't defer compilation in viewport image render, since we can't re-sync. */
  const bool use_deferred_compilation = !inst_.is_viewport_image_render;
  GPUMaterial *gpumat = inst_.shaders.material_shader_get(material,
                                                          material->nodetree,
                                                          MAT_PIPE_POST_PROCESS,
                                                          MAT_GEOM_WORLD,
                                                          use_deferred_compilation,
                                                          nullptr);

  switch (GPU_material_status(gpumat)) {
    case GPU_MAT_SUCCESS:
      if (GPU_material_optimization_status(gpumat) == GPU_MAT_OPTIMIZATION_QUEUED) {
        inst_.materials.queued_optimize_shaders_count++;
      }
      break;
    case GPU_MAT_QUEUED:
      inst_.materials.queued_shaders_count++;
      return;
    case GPU_MAT_FAILED:
    default:
      return;
  }

  inst_.manager->register_layer_attributes(gpumat);

  volumes_.append(std::make_unique<Volume>(object));
  Volume &volume = *volumes_.last();
  volume.priority = object ? object->post_process_priority : std::numeric_limits<int>::min();
  volume.unbound = object == nullptr || object->post_process_unbound;
  volume.use_scene_depth = GPU_material_flag_get(gpumat, GPU_MATFLAG_SCENE_DEPTH);

  PassSimple &pass = volume.pass;
  pass.init();
  pass.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_BLEND_ALPHA_RGB);
  pass.texture_copy(&post_process_source_tx_, &post_process_input_tx_);
  pass.material_set(*inst_.manager, gpumat, false, inst_.anisotropic_filtering);
  pass.push_constant("post_process_weight", &volume.weight);
  pass.bind_texture(POST_PROCESS_INPUT_TEX_SLOT, &post_process_input_tx_);
  if (volume.use_scene_depth) {
    pass.bind_texture(POST_PROCESS_DEPTH_TEX_SLOT, &post_process_depth_tx_);
  }
  else {
    /* Keep the resource table fully bound without allocating a depth snapshot. This sampler is
     * unused by materials that do not contain Scene Depth. */
    pass.bind_texture(POST_PROCESS_DEPTH_TEX_SLOT, &post_process_input_tx_);
  }
  pass.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
  pass.bind_resources(inst_.uniform_data);
  pass.bind_resources(inst_.sampling);
  pass.bind_resources(inst_.lights);
  pass.bind_resources(inst_.shadows);
  pass.draw_procedural(GPU_PRIM_TRIS, 1, 3);
}

static float post_process_weight_get(const Object &object, const float3 &view_origin)
{
  if (object.post_process_unbound) {
    return 1.0f;
  }

  const std::optional<Bounds<float3>> bounds = BKE_object_boundbox_get(&object);
  if (!bounds.has_value()) {
    return 0.0f;
  }

  const float3 local_origin = math::transform_point(object.world_to_object(), view_origin);
  const float3 min_distance = local_origin - bounds->min;
  const float3 max_distance = bounds->max - local_origin;
  if (object.post_process_blend_radius <= 0.0f) {
    return math::reduce_min(math::min(min_distance, max_distance)) < 0.0f ? 0.0f : 1.0f;
  }

  /* Evaluate the signed box distance in scale-corrected local space. Inside distances are
   * negative and clamp to full weight; outside distances fade to zero over the blend radius. */
  const float4x4 &object_to_world = object.object_to_world();
  const float3 axis_scale = {math::length(object_to_world.x_axis()),
                             math::length(object_to_world.y_axis()),
                             math::length(object_to_world.z_axis())};
  const float3 signed_axis_distance = math::max(-min_distance, -max_distance) * axis_scale;
  const float signed_distance = math::length(math::max(signed_axis_distance, float3(0.0f))) +
                                math::min(math::reduce_max(signed_axis_distance), 0.0f);
  return math::clamp(1.0f - signed_distance / object.post_process_blend_radius, 0.0f, 1.0f);
}

void PostProcessPipeline::render(View &view, Framebuffer &combined_fb, int2 extent)
{
  Vector<Volume *, 8> active_volumes;
  bool needs_scene_depth = false;
  for (const std::unique_ptr<Volume> &volume : volumes_) {
    volume->weight = volume->unbound ? 1.0f :
                                       post_process_weight_get(*volume->object, view.location());
    if (volume->weight > 0.0f) {
      active_volumes.append(volume.get());
      needs_scene_depth |= volume->use_scene_depth;
    }
  }

  if (active_volumes.is_empty()) {
    return;
  }

  std::sort(active_volumes.begin(), active_volumes.end(), [](const Volume *a, const Volume *b) {
    if (a->priority != b->priority) {
      return a->priority < b->priority;
    }
    if (a->object == nullptr || b->object == nullptr) {
      return a->object == nullptr && b->object != nullptr;
    }
    const int name_order = strcmp(a->object->id.name + 2, b->object->id.name + 2);
    if (name_order != 0) {
      return name_order < 0;
    }
    return a->object < b->object;
  });

  /* Sampling the combined buffer while writing to it is invalid, so snapshot it before every
   * stage. This also makes Post Process Input 0 the result of the preceding volume. */
  post_process_source_tx_ = inst_.render_buffers.combined_tx;
  post_process_input_tx_.acquire_2d(extent, inst_.render_buffers.color_format);

  if (needs_scene_depth) {
    /* Take one copy before drawing. Post-process materials must never sample the depth texture
     * attached to combined_fb. The depth snapshot is shared by every stage in this chain. */
    post_process_depth_source_tx_ = inst_.render_buffers.depth_tx;
    post_process_depth_tx_.acquire_2d(extent, inst_.render_buffers.depth_format);
    GPU_framebuffer_bind(combined_fb);
    inst_.manager->submit(depth_copy_ps_, view);
  }

  for (Volume *volume : active_volumes) {
    GPU_framebuffer_bind(combined_fb);
    inst_.manager->submit(volume->pass, view);
  }

  post_process_input_tx_.release();
  post_process_source_tx_ = nullptr;
  if (needs_scene_depth) {
    post_process_depth_tx_.release();
    post_process_depth_source_tx_ = nullptr;
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Shadow Pipeline
 *
 * \{ */

void ShadowPipeline::sync()
{
  render_ps_.init();

  {
    DRWState state = DRW_STATE_WRITE_DEPTH | DRW_STATE_DEPTH_LESS;

    draw::PassMain::Sub &pass = render_ps_.sub("Shadow.Surface");
    pass.state_set(state);
    pass.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
    pass.bind_ssbo(SHADOW_RENDER_VIEW_BUF_SLOT, &inst_.shadows.render_view_buf_);
    pass.bind_image(SHADOW_ATLAS_IMG_SLOT, inst_.shadows.atlas_tx_);
    pass.bind_ssbo(SHADOW_RENDER_MAP_BUF_SLOT, &inst_.shadows.render_map_buf_);
    pass.bind_ssbo(SHADOW_PAGE_INFO_SLOT, &inst_.shadows.pages_infos_data_);
    pass.bind_resources(inst_.uniform_data);
    pass.bind_resources(inst_.sampling);
    surface_double_sided_ps_ = &pass.sub("Shadow.Surface.Double-Sided");
    surface_single_sided_ps_ = &pass.sub("Shadow.Surface.Single-Sided");
    surface_single_sided_ps_->state_set(state | DRW_STATE_CULL_BACK);
  }
}

PassMain::Sub *ShadowPipeline::surface_material_add(blender::Material *material,
                                                    GPUMaterial *gpumat)
{
  PassMain::Sub *pass = (material->blend_flag & MA_BL_CULL_BACKFACE_SHADOW) ?
                            surface_single_sided_ps_ :
                            surface_double_sided_ps_;
  return &pass->sub(GPU_material_get_name(gpumat));
}

void ShadowPipeline::render(View &view)
{
  inst_.manager->submit(render_ps_, view);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Prepass
 *
 * Helper class for handling prepasses in Forward and Deferred pipelines.
 * \{ */

void Prepass::init(DRWState extra_state,
                   bool supports_motion_vectors,
                   bool supports_raycast_visibility,
                   FunctionRef<void(PassMain &pass)> pass_setup_cb)
{
  common_state_ = DRW_STATE_WRITE_DEPTH | DRW_STATE_CLIP_CONTROL_UNIT_RANGE |
                  inst_.film.depth.test_state | extra_state;
  supports_motion_vectors_ = supports_motion_vectors;
  supports_raycast_visibility_ = supports_raycast_visibility;

  auto pass_setup = [&](PassMain &pass) {
    pass.init();
    /* Common resources. */
    pass.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
    pass.bind_resources(inst_.uniform_data);
    pass.bind_resources(inst_.velocity);
    pass.bind_resources(inst_.sampling);
    if (pass_setup_cb) {
      pass_setup_cb(pass);
    }
  };
  pass_setup(pass_);
  pass_setup(pass_hide_from_raycast_);

  static constexpr const char
      *subpass_names[2 /*hide from raycast*/][2 /*double sided*/][2 /*moving*/][2 /*write id*/] = {
          {{{"SingleSided.Static", "SingleSided.Static.ID"},
            {"SingleSided.Moving", "SingleSided.Moving.ID"}},
           {{"DoubleSided.Static", "DoubleSided.Static.ID"},
            {"DoubleSided.Moving", "DoubleSided.Moving.ID"}}},
          {{{"HideFromRaycast.SingleSided.Static", ""},
            {"HideFromRaycast.SingleSided.Moving", ""}},
           {{"HideFromRaycast.DoubleSided.Static", ""},
            {"HideFromRaycast.DoubleSided.Moving", ""}}}};

  for (bool hide_from_raycast : {false, true}) {
    for (bool double_sided : {false, true}) {
      for (bool moving : {false, true}) {
        for (bool write_id : {false, true}) {
          PassMain::Sub *&sub = subs_[hide_from_raycast][double_sided][moving][write_id];
          PassMain::Sub *&setup_sub =
              setup_subs_[hide_from_raycast][double_sided][moving][write_id];
          if ((hide_from_raycast && write_id) || (!supports_motion_vectors && moving) ||
              (!supports_raycast_visibility && !hide_from_raycast))
          {
            /* Never needed.
             * Object IDs are only used for checking raycast self-hits.
             * If the pipeline doesn't support motion vectors, Prepass::add should always be called
             * with has_motion == false.
             * If the pipeline doesn't support raycast visibility, Prepass::add should always be
             * called with hide_from_raycast == true. */
            sub = nullptr;
            setup_sub = nullptr;
            continue;
          }
          PassMain &pass = hide_from_raycast ? pass_hide_from_raycast_ : pass_;
          sub = &pass.sub(subpass_names[hide_from_raycast][double_sided][moving][write_id]);
          setup_sub = &sub->sub("Setup");
        }
      }
    }
  }

  dummy_raycast_depth_tx_.ensure_2d(RenderBuffers::depth_format, int2(1));
  dummy_raycast_id_tx_.ensure_2d(RenderBuffers::object_id_format, int2(1));
  dummy_raycast_normal_tx_.ensure_2d(RenderBuffers::prepass_normal_format, int2(1));
}

PassMain::Sub *Prepass::add(blender::Material *blender_mat,
                            GPUMaterial *gpumat,
                            bool has_motion,
                            bool hide_from_raycast)
{
  const bool double_sided = !(blender_mat->blend_flag & MA_BL_CULL_BACKFACE);
  const bool has_raycast = GPU_material_flag_get(gpumat, GPU_MATFLAG_RAYCAST);
  const bool write_id = has_raycast && !hide_from_raycast;

  PassMain::Sub &sub = subs_[hide_from_raycast][double_sided][has_motion][write_id]->sub(
      GPU_material_get_name(gpumat));
  if (has_raycast) {
    /* NOTE: Bound per subpass since material textures could override these slots. */
    sub.bind_texture(RAYCAST_DEPTH_TEX_SLOT,
                     hide_from_raycast ? &inst_.render_buffers.raycast_depth_tx :
                                         &dummy_raycast_depth_tx_);
    sub.bind_texture(OBJECT_ID_TEX_SLOT,
                     hide_from_raycast ? &inst_.render_buffers.object_id_tx :
                                         &dummy_raycast_id_tx_);
    sub.bind_texture(PREPASS_NORMAL_TEX_SLOT,
                     hide_from_raycast ? &inst_.render_buffers.prepass_normal_tx :
                                         &dummy_raycast_normal_tx_);
  }
  return &sub;
}

void Prepass::end_sync()
{
  const bool has_raycast = inst_.pipelines.has_raycast;

  for (bool hide_from_raycast : {false, true}) {
    for (bool double_sided : {false, true}) {
      for (bool moving : {false, true}) {
        for (bool write_id : {false, true}) {
          PassMain::Sub *sub = setup_subs_[hide_from_raycast][double_sided][moving][write_id];
          if (!sub) {
            continue;
          }
          const bool write_raycast = has_raycast && !hide_from_raycast;
          const bool write_motion = supports_motion_vectors_ && moving;
          DRWState state = common_state_;
          SET_FLAG_FROM_TEST(state, !double_sided, DRW_STATE_CULL_BACK);
          SET_FLAG_FROM_TEST(state, write_raycast || write_motion, DRW_STATE_WRITE_COLOR);
          sub->state_set(state);
          /* Hide-from-raycast sub-passes are drawn on a frame-buffer without the prepass
           * normal/object-ID attachments, so those are ignored in the transition (see #render). */
          sub->subpass_transition(
              GPU_ATTACHMENT_WRITE,
              {write_raycast ? GPU_ATTACHMENT_WRITE : GPU_ATTACHMENT_IGNORE, /* normal */
               (write_raycast && write_id) ? GPU_ATTACHMENT_WRITE : GPU_ATTACHMENT_IGNORE,
               write_motion ? GPU_ATTACHMENT_WRITE : GPU_ATTACHMENT_IGNORE});
        }
      }
    }
  }

  /* First HideFromRaycast Subpass. */
  if (has_raycast && supports_raycast_visibility_) {
    setup_subs_[true][false][false][false]->texture_copy(&fb_depth_tx_,
                                                         &inst_.render_buffers.raycast_depth_tx);
  }
}

void Prepass::render(View &view,
                     Framebuffer &prepass_hide_from_raycast_fb,
                     gpu::Texture *fb_depth_tx,
                     bool can_raycast)
{
  fb_depth_tx_ = fb_depth_tx;

  /* Raycast-visible objects must not ray-cast against the prepass (that would self-hit the
   * buffers they write), so disable ray-casting for the main pass. */
  bool32_t can_raycast_orig = inst_.uniform_data.pipeline.can_raycast;
  if (assign_if_different(inst_.uniform_data.pipeline.can_raycast, bool32_t(false))) {
    inst_.uniform_data.pipeline.push_update();
  }
  inst_.manager->submit(pass_, view);

  if (!pass_hide_from_raycast_.is_empty()) {
    /* The prepass normal/object-ID attachments must be stored to memory before the hide
     * sub-passes sample them, so draw them on a frame-buffer without those attachments. */
    if (assign_if_different(inst_.uniform_data.pipeline.can_raycast, bool32_t(can_raycast))) {
      inst_.uniform_data.pipeline.push_update();
    }
    gpu::FrameBuffer *write_fb = GPU_framebuffer_active_get();
    GPU_framebuffer_bind(prepass_hide_from_raycast_fb);
    inst_.manager->submit(pass_hide_from_raycast_, view);
    if (write_fb != nullptr) {
      GPU_framebuffer_bind(write_fb);
    }
  }

  /* The #pipeline uniform is shared with the subsequent passes, so restore the original value
   * so they keep ray-casting (the main pass above disabled it to avoid self-hits). */
  if (assign_if_different(inst_.uniform_data.pipeline.can_raycast, can_raycast_orig)) {
    inst_.uniform_data.pipeline.push_update();
  }
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Forward Pass
 *
 * NPR materials (using Closure to RGBA) or material using ALPHA_BLEND.
 * \{ */

void ForwardPipeline::sync()
{
  camera_forward_ = inst_.camera.forward();
  has_opaque_ = false;
  has_transparent_ = false;
  has_colored_transparency_ = false;
  has_holdout_ = false;
  has_scene_color_ = false;
  has_scene_depth_ = false;
  has_custom_depth_stencil_ = false;

  prepass_.init({}, true, false);

  {
    opaque_ps_.init();

    {
      /* Common resources. */
      opaque_ps_.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);

      opaque_ps_.bind_resources(inst_.uniform_data);
      opaque_ps_.bind_resources(inst_.lights);
      opaque_ps_.bind_resources(inst_.shadows);
      opaque_ps_.bind_resources(inst_.volume.result);
      opaque_ps_.bind_resources(inst_.sampling);
      opaque_ps_.bind_resources(inst_.hiz_buffer.front);
      opaque_ps_.bind_resources(inst_.volume_probes);
      opaque_ps_.bind_resources(inst_.sphere_probes);
      opaque_ps_.bind_resources(inst_.planar_probes);
    }

    const DRWState state = DRW_STATE_WRITE_COLOR | DRW_STATE_CLIP_CONTROL_UNIT_RANGE |
                           DRW_STATE_DEPTH_EQUAL;

    static constexpr const char *subpass_names[2 /*Raycast*/][2 /*DoubleSided*/] = {
        {"NoRaycast.SingleSided", "NoRaycast.DoubleSided"},
        {"Raycast.SingleSided", "Raycast.DoubleSided"}};

    for (bool raycast : {false, true}) {
      for (bool double_sided : {false, true}) {
        PassMain::Sub *&pass = opaque_subpasses_[raycast][double_sided];
        pass = &opaque_ps_.sub(subpass_names[raycast][double_sided]);
        pass->state_set(double_sided ? state : (state | DRW_STATE_CULL_BACK));
        if (raycast) {
          pass->bind_texture(RAYCAST_DEPTH_TEX_SLOT, &inst_.render_buffers.raycast_depth_tx);
          pass->bind_texture(OBJECT_ID_TEX_SLOT, &inst_.render_buffers.object_id_tx);
          pass->bind_texture(PREPASS_NORMAL_TEX_SLOT, &inst_.render_buffers.prepass_normal_tx);
        }
      }
    }
  }
  {
    transparent_ps_.init();
    /* Workaround limitation of PassSortable. Use dummy pass that will be sorted first in all
     * circumstances. */
    PassMain::Sub &sub = transparent_ps_.sub("ResourceBind", -FLT_MAX);
    transparent_resource_subpass_ = &sub;

    /* Common resources. */

    /* Textures. */
    sub.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);

    sub.bind_resources(inst_.uniform_data);
    sub.bind_resources(inst_.lights);
    sub.bind_resources(inst_.shadows);
    sub.bind_resources(inst_.volume.result);
    sub.bind_resources(inst_.sampling);
    sub.bind_resources(inst_.hiz_buffer.front);
    sub.bind_resources(inst_.volume_probes);
    sub.bind_resources(inst_.sphere_probes);
    sub.bind_resources(inst_.planar_probes);
  }

  /* Custom Depth/Stencil pass (drawn before transparency).
   * One pass per stencil priority (see #ForwardPipeline::custom_depth_stencil_groups_). */
  {
    const DRWState state = DRW_STATE_WRITE_COLOR | DRW_STATE_WRITE_DEPTH |
                           DRW_STATE_CLIP_CONTROL_UNIT_RANGE | inst_.film.depth.test_state;

    static constexpr const char *subpass_names[2 /*DoubleSided*/] = {
        "CustomDepthStencil.SingleSided",
        "CustomDepthStencil.DoubleSided"};

    for (CustomDepthStencilGroup &group : custom_depth_stencil_groups_) {
      group.is_used = false;

      PassMain &ps = group.ps;
      ps.init();

      {
        /* Common resources. */
        ps.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);

        ps.bind_resources(inst_.uniform_data);
        ps.bind_resources(inst_.sampling);
        ps.bind_texture(CUSTOM_STENCIL_PREV_TEX_SLOT, &custom_stencil_prev_tx_);
      }

      for (bool double_sided : {false, true}) {
        PassMain::Sub *&pass = group.subpasses[double_sided];
        pass = &ps.sub(subpass_names[double_sided]);
        pass->state_set(double_sided ? state : (state | DRW_STATE_CULL_BACK));
      }
    }
  }

  {
    gpu::Shader *sh = inst_.shaders.static_shader_get(TRANSPARENCY_RESOLVE);

    resolve_ps_.init();
    resolve_ps_.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_BLEND_CUSTOM);
    resolve_ps_.shader_set(sh);
    resolve_ps_.bind_texture("transparency_r_tx", &transp_buffer_.r_channel_tx);
    resolve_ps_.bind_texture("transparency_g_tx", &transp_buffer_.g_channel_tx);
    resolve_ps_.bind_texture("transparency_b_tx", &transp_buffer_.b_channel_tx);
    resolve_ps_.bind_texture("transparency_a_tx", &transp_buffer_.a_channel_tx);
    resolve_ps_.bind_image("rp_color_img", &inst_.render_buffers.rp_color_tx);
    resolve_ps_.bind_image("rp_value_img", &inst_.render_buffers.rp_value_tx);
    resolve_ps_.bind_resources(inst_.uniform_data);
    resolve_ps_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  }
}

void ForwardPipeline::end_sync()
{
  inst_.pipelines.data.use_monochromatic_transmittance = !use_colored_transparency();
  prepass_.end_sync();
}

PassMain::Sub *ForwardPipeline::prepass_opaque_add(blender::Material *blender_mat,
                                                   GPUMaterial *gpumat,
                                                   bool has_motion)
{
  BLI_assert_msg(GPU_material_flag_get(gpumat, GPU_MATFLAG_TRANSPARENT) == false,
                 "Forward Transparent should be registered directly without calling "
                 "PipelineModule::material_add()");

  /* If material is fully additive or transparent, we can skip the opaque prepass. */
  /* TODO(fclem): To skip it, we need to know if the transparent BSDF is fully white AND if there
   * is no mix shader (could do better constant folding but that's expensive). */

  has_opaque_ = true;
  return prepass_.add(blender_mat, gpumat, has_motion, true);
}

PassMain::Sub *ForwardPipeline::material_opaque_add(const Object *ob,
                                                    blender::Material *blender_mat,
                                                    GPUMaterial *gpumat)
{
  BLI_assert_msg(GPU_material_flag_get(gpumat, GPU_MATFLAG_TRANSPARENT) == false,
                 "Forward Transparent should be registered directly without calling "
                 "PipelineModule::material_add()");
  has_holdout_ |= GPU_material_flag_get(gpumat, GPU_MATFLAG_HOLDOUT) ||
                  (ob->base_flag & BASE_HOLDOUT) || (ob->visibility_flag & OB_HOLDOUT);
  PassMain::Sub *pass = get_opaque_subpass(blender_mat, gpumat);
  has_opaque_ = true;
  return &pass->sub(GPU_material_get_name(gpumat));
}

void ForwardPipeline::transparent_add(const Object *ob,
                                      const float3 &ob_location,
                                      blender::Material *blender_mat,
                                      GPUMaterial *gpumat,
                                      PassMain::Sub *&r_prepass_subpass,
                                      PassMain::Sub *&r_material_subpass)
{
  DRWState prepass_state = DRW_STATE_WRITE_DEPTH | DRW_STATE_CLIP_CONTROL_UNIT_RANGE |
                           inst_.film.depth.test_state;

  DRWState material_state = DRW_STATE_WRITE_COLOR | DRW_STATE_BLEND_TRANSPARENCY |
                            DRW_STATE_CLIP_CONTROL_UNIT_RANGE | inst_.film.depth.test_state;

  if (blender_mat->blend_flag & MA_BL_CULL_BACKFACE) {
    prepass_state |= DRW_STATE_CULL_BACK;
    material_state |= DRW_STATE_CULL_BACK;
  }

  has_transparent_ = true;
  has_colored_transparency_ |= GPU_material_flag_get(gpumat,
                                                     GPU_MATFLAG_TRANSPARENT_MAYBE_COLORED);
  has_holdout_ |= GPU_material_flag_get(gpumat, GPU_MATFLAG_HOLDOUT) ||
                  (ob->base_flag & BASE_HOLDOUT) || (ob->visibility_flag & OB_HOLDOUT);
  /* Must be checked here too,
   * since this function is not called from PipelineModule::material_add. */
  inst_.pipelines.has_raycast |= GPU_material_flag_get(gpumat, GPU_MATFLAG_RAYCAST);

  /* Must match the `use_forward_lighting && use_transparency` condition on previous_layer_hiz /
   * previous_layer_radiance. */
  const bool bind_previous_layer = GPU_material_flag_get(gpumat, GPU_MATFLAG_TRANSPARENT);
  /* Materials using the Scene Color node read the previous layer radiance from a dedicated
   * texture that includes the blended surfaces drawn behind them (see below). The Scene Depth and
   * Scene Normal nodes only read the HiZ buffer which is not affected by blended surfaces. */
  const bool use_scene_color = bind_previous_layer &&
                               GPU_material_flag_get(gpumat, GPU_MATFLAG_SCENE_COLOR);
  has_scene_color_ |= use_scene_color;
  /* Scene Depth / Scene Normal read the previous layer HiZ. Give them a depth snapshot that also
   * contains the blended surfaces drawn behind that write depth. */
  const bool use_scene_depth = bind_previous_layer &&
                               GPU_material_flag_get(gpumat, GPU_MATFLAG_SCENE_DEPTH);
  has_scene_depth_ |= use_scene_depth;
  /* Custom Depth/Stencil node. Only works with blended materials (forward pipeline). */
  const bool use_custom_depth_stencil = bind_previous_layer &&
                                        GPU_material_flag_get(gpumat, GPU_MATFLAG_CUSTOM_DEPTH_STENCIL);
  has_custom_depth_stencil_ |= use_custom_depth_stencil;

  /* Transparent needs to use one sub pass per object to support reordering.
   * NOTE: Pre-pass needs to be created first in order to be sorted first. */
  float sorting_value = math::dot(ob_location, camera_forward_);

  const bool has_raycast = GPU_material_flag_get(gpumat, GPU_MATFLAG_RAYCAST);

  /* Scene Color snapshot.
   * Created before the pre-pass and the material sub-pass so that it is sorted right before them
   * (sub-passes with the same sorting value keep their creation order). It:
   * - copies the combined buffer (deferred / opaque result) to #scene_color_tx_,
   * - composites on top of it what was already accumulated in the transparency buffer.
   * The result is what is visible behind this object. This is done in a separate frame-buffer
   * since the transparency buffer cannot be sampled while it is attached to #transparent_fb. */
  if (use_scene_depth) {
    PassMain::Sub *pass = &transparent_ps_.sub("SceneDepth", sorting_value);
    pass->texture_copy(&depth_tx_ptr_, &scene_depth_tx_);
  }
  if (use_scene_color) {
    PassMain::Sub *pass = &transparent_ps_.sub("SceneColor", sorting_value);
    pass->texture_copy(&scene_color_source_tx_, &scene_color_tx_);
    pass->framebuffer_set(&scene_color_fb_);
    pass->state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_BLEND_CUSTOM);
    pass->shader_set(inst_.shaders.static_shader_get(TRANSPARENCY_RESOLVE));
    pass->bind_texture("transparency_r_tx", &transp_buffer_.r_channel_tx);
    pass->bind_texture("transparency_g_tx", &transp_buffer_.g_channel_tx);
    pass->bind_texture("transparency_b_tx", &transp_buffer_.b_channel_tx);
    pass->bind_texture("transparency_a_tx", &transp_buffer_.a_channel_tx);
    pass->bind_image("rp_color_img", &inst_.render_buffers.rp_color_tx);
    pass->bind_image("rp_value_img", &inst_.render_buffers.rp_value_tx);
    pass->bind_resources(inst_.uniform_data);
    pass->draw_procedural(GPU_PRIM_TRIS, 1, 3);
  }

  /* Texture holding the radiance behind this object. */
  gpu::Texture **radiance_previous_layer_tx = use_scene_color ?
                                                  &scene_color_tx_ :
                                                  &inst_.render_buffers.combined_tx;
  /* Texture holding the depth behind this object. */
  gpu::Texture **hiz_previous_layer_tx = use_scene_depth ? &scene_depth_tx_ :
                                                           &inst_.hiz_buffer.back.ref_tx_;

  /* Prepass */
  if (blender_mat->blend_flag & MA_BL_HIDE_BACKFACE) {
    PassMain::Sub *pass = &transparent_ps_.sub(GPU_material_get_name(gpumat), sorting_value);
    if (use_scene_color) {
      /* Restore the frame-buffer changed by the Scene Color sub-pass. */
      pass->framebuffer_set(&transparent_fb_ptr_);
    }
    pass->state_set(prepass_state);
    pass->material_set(*inst_.manager, gpumat, true, inst_.anisotropic_filtering);
    if (bind_previous_layer) {
      pass->bind_texture(HIZ_PREVIOUS_LAYER_TEX_SLOT, hiz_previous_layer_tx);
      pass->bind_texture(RADIANCE_PREVIOUS_LAYER_TEX_SLOT, radiance_previous_layer_tx);
    }
    if (has_raycast) {
      pass->bind_texture(RAYCAST_DEPTH_TEX_SLOT, &inst_.render_buffers.raycast_depth_tx);
      pass->bind_texture(OBJECT_ID_TEX_SLOT, &inst_.render_buffers.object_id_tx);
      pass->bind_texture(PREPASS_NORMAL_TEX_SLOT, &inst_.render_buffers.prepass_normal_tx);
    }
    r_prepass_subpass = pass;
  }

  /* Material */
  {
    PassMain::Sub *pass = &transparent_ps_.sub(GPU_material_get_name(gpumat), sorting_value);
    if (use_scene_color) {
      /* Restore the frame-buffer changed by the Scene Color sub-pass. */
      pass->framebuffer_set(&transparent_fb_ptr_);
    }
    pass->state_set(material_state);
    pass->material_set(*inst_.manager, gpumat, true, inst_.anisotropic_filtering);
    if (bind_previous_layer) {
      pass->bind_texture(HIZ_PREVIOUS_LAYER_TEX_SLOT, hiz_previous_layer_tx);
      pass->bind_texture(RADIANCE_PREVIOUS_LAYER_TEX_SLOT, radiance_previous_layer_tx);
    }
    if (has_raycast) {
      pass->bind_texture(RAYCAST_DEPTH_TEX_SLOT, &inst_.render_buffers.raycast_depth_tx);
      pass->bind_texture(OBJECT_ID_TEX_SLOT, &inst_.render_buffers.object_id_tx);
      pass->bind_texture(PREPASS_NORMAL_TEX_SLOT, &inst_.render_buffers.prepass_normal_tx);
    }
    r_material_subpass = pass;
  }
}

void ForwardPipeline::TransparencyBuffer::acquire(int2 extent, bool use_colored_transparency)
{
  eGPUTextureUsage usage = GPU_TEXTURE_USAGE_ATTACHMENT | GPU_TEXTURE_USAGE_SHADER_READ;

  if (!use_colored_transparency) {
    r_channel_tx.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16_16_16, usage);
    /* Dummy texture for validation. Will not be sampled or attached. */
    g_channel_tx.acquire_2d(int2(1), gpu::TextureFormat::UNORM_8_8_8_8);
    b_channel_tx.acquire_2d(int2(1), gpu::TextureFormat::UNORM_8_8_8_8);
    a_channel_tx.acquire_2d(int2(1), gpu::TextureFormat::UNORM_8_8_8_8);
  }
  else {
    r_channel_tx.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16, usage);
    g_channel_tx.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16, usage);
    b_channel_tx.acquire_2d(extent, gpu::TextureFormat::SFLOAT_16_16, usage);
    a_channel_tx.acquire_2d(extent, gpu::TextureFormat::UNORM_8_8, usage);
  }
}

void ForwardPipeline::TransparencyBuffer::release()
{
  r_channel_tx.release();
  g_channel_tx.release();
  b_channel_tx.release();
  a_channel_tx.release();
}

bool ForwardPipeline::use_colored_transparency() const
{
  /* Holdout also enables transparency since it uses the 4th target. */
  return has_colored_transparency_ || has_holdout_;
}

void ForwardPipeline::render(View &view,
                             gpu::Texture *depth_tx,
                             Framebuffer &prepass_fb,
                             Framebuffer &prepass_hide_from_raycast_fb,
                             Framebuffer &transparent_fb,
                             Framebuffer &combined_fb,
                             int2 extent)
{
  /* We need to ensure the pipeline runs if outputting the transparent render-pass (see #154895).
   */
  if (!has_transparent_ && !has_opaque_ && !has_custom_depth_stencil_ &&
      inst_.render_buffers.data.transparent_id == -1)
  {
    return;
  }

  inst_.hiz_buffer.swap_layer();

  GPU_debug_group_begin("Forward.Opaque");

  prepass_fb.bind();
  prepass_.render(view, prepass_hide_from_raycast_fb, nullptr, true);

  inst_.hiz_buffer.set_dirty();
  inst_.hiz_buffer.update();

  inst_.shadows.render(view, extent);
  inst_.volume_probes.set_view(view);
  inst_.sphere_probes.set_view(view);

  transp_buffer_.acquire(extent, use_colored_transparency());

  if (!use_colored_transparency()) {
    /* NOTE: When using Vulkan this triggers a (false positive) validation warning about writing to
     * an attachment that isn't filled. The warning could be removed by adding dummy attachments,
     * recompiling the shader, etc. But it is not worth the hassle.
     *
     * VUID: Undefined-Value-ShaderOutputNotConsumed-DynamicRendering
     * MessageId: 0x46877e3e
     */
    transparent_fb.ensure(GPU_ATTACHMENT_TEXTURE(depth_tx),
                          GPU_ATTACHMENT_TEXTURE(transp_buffer_.r_channel_tx));
  }
  else {
    transparent_fb.ensure(GPU_ATTACHMENT_TEXTURE(depth_tx),
                          GPU_ATTACHMENT_TEXTURE(transp_buffer_.r_channel_tx),
                          GPU_ATTACHMENT_TEXTURE(transp_buffer_.g_channel_tx),
                          GPU_ATTACHMENT_TEXTURE(transp_buffer_.b_channel_tx),
                          GPU_ATTACHMENT_TEXTURE(transp_buffer_.a_channel_tx));
  }

  transparent_fb_ptr_ = transparent_fb;
  depth_tx_ptr_ = depth_tx;

  if (has_scene_depth_) {
    scene_depth_tx_.acquire_2d(extent, inst_.render_buffers.depth_format);
  }

  /* Custom Depth/Stencil pass resources. */
  if (has_custom_depth_stencil_) {
    custom_depth_tx_.acquire_2d(extent, gpu::TextureFormat::SFLOAT_32);
    custom_stencil_tx_.acquire_2d(extent, gpu::TextureFormat::UINT_8);
    custom_stencil_prev_tx_.acquire_2d(extent, gpu::TextureFormat::UINT_8);
    custom_depth_stencil_depth_tx_.acquire_2d(extent, inst_.render_buffers.depth_format);
    custom_depth_stencil_fb_.ensure(GPU_ATTACHMENT_TEXTURE(custom_depth_stencil_depth_tx_),
                                    GPU_ATTACHMENT_TEXTURE(custom_depth_tx_),
                                    GPU_ATTACHMENT_TEXTURE(custom_stencil_tx_));
  }

  /* Source of the Scene Color snapshots (see #transparent_add). */
  scene_color_source_tx_ = inst_.render_buffers.combined_tx;
  const bool scene_color_with_world = has_scene_color_ &&
                                      inst_.pipelines.background.is_world_faded();

  if (has_scene_color_) {
    scene_color_tx_.acquire_2d(extent, inst_.render_buffers.color_format);
    scene_color_fb_.ensure(GPU_ATTACHMENT_NONE, GPU_ATTACHMENT_TEXTURE(scene_color_tx_));
  }

  if (scene_color_with_world) {
    /* The combined buffer only has the faded world (black with a transparent film). Add the rest
     * of it to a copy that is used as the base of the snapshots. Done once, with the depth of the
     * opaque geometry only: blended surfaces are composited on top of it by the snapshots. */
    scene_color_base_tx_.acquire_2d(extent, inst_.render_buffers.color_format);
    GPU_texture_copy(scene_color_base_tx_, inst_.render_buffers.combined_tx);
    scene_color_base_fb_.ensure(GPU_ATTACHMENT_TEXTURE(depth_tx),
                                GPU_ATTACHMENT_TEXTURE(scene_color_base_tx_));
    inst_.pipelines.background.render_faded_part(view, scene_color_base_fb_);
    scene_color_source_tx_ = scene_color_base_tx_;
  }

  transparent_fb.bind();

  if (use_colored_transparency()) {
    /* Split channel targets. Radiance in 1st channel, transmittance in 2nd channel. */
    transparent_fb.clear_color(float4(0.0f, 1.0f, 0.0f, 0.0f));
  }
  else {
    transparent_fb.clear_color(float4(0.0f, 0.0f, 0.0f, 1.0f));
  }

  if (has_opaque_) {
    inst_.manager->submit(opaque_ps_, view);
  }

  GPU_debug_group_end();

  /* Custom Depth/Stencil pass (drawn after opaque, before transparency). */
  if (has_custom_depth_stencil_) {
    GPU_debug_group_begin("Forward.CustomDepthStencil");
    custom_depth_stencil_fb_.bind();
    /* The depth and stencil outputs are only cleared once. They accumulate across priorities. */
    custom_depth_stencil_fb_.clear_color(float4(0.0f, 0.0f, 0.0f, 0.0f));
    /* Render from lowest to highest priority. Each group starts with a fresh hardware depth buffer
     * so that it does not depth test against the groups of lower priority. This makes a higher
     * priority object always overwrite the depth and stencil of the lower priority ones wherever
     * it is rasterized, even if they intersect or are coplanar. */
    for (CustomDepthStencilGroup &group : custom_depth_stencil_groups_) {
      if (!group.is_used) {
        continue;
      }
      /* Snapshot of the stencil written by the lower priority groups. Objects using
       * a Stencil Write Mask (#eObjectCustomStencilWriteMask) read it to keep the other bits. */
      GPU_texture_copy(custom_stencil_prev_tx_, custom_stencil_tx_);
      custom_depth_stencil_fb_.bind();
      custom_depth_stencil_fb_.clear_depth(inst_.film.depth.clear_value);
      inst_.manager->submit(group.ps, view);
    }
    GPU_debug_group_end();
    transparent_fb.bind();
  }

  /* Bind custom depth/stencil textures for transparent pass (and any subsequent passes). */
  if (has_custom_depth_stencil_) {
    transparent_resource_subpass_->bind_texture(CUSTOM_DEPTH_TEX_SLOT, &custom_depth_tx_);
    transparent_resource_subpass_->bind_texture(CUSTOM_STENCIL_TEX_SLOT, &custom_stencil_tx_);
  }

  if (has_transparent_) {
    inst_.manager->submit(transparent_ps_, view);
  }

  combined_fb.bind();
  inst_.manager->submit(resolve_ps_, view);

  if (scene_color_with_world) {
    scene_color_base_tx_.release();
  }
  if (has_scene_color_) {
    scene_color_tx_.release();
  }
  scene_color_source_tx_ = nullptr;
  if (has_scene_depth_) {
    scene_depth_tx_.release();
  }
  if (has_custom_depth_stencil_) {
    custom_depth_tx_.release();
    custom_stencil_tx_.release();
    custom_stencil_prev_tx_.release();
    custom_depth_stencil_depth_tx_.release();
  }
  transparent_fb_ptr_ = nullptr;
  depth_tx_ptr_ = nullptr;
  transp_buffer_.release();
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Deferred Layer
 * \{ */

void DeferredLayerBase::gbuffer_pass_sync(Instance &inst)
{
  gbuffer_ps_.init();
  gbuffer_ps_.subpass_transition(GPU_ATTACHMENT_WRITE,
                                 {GPU_ATTACHMENT_WRITE,
                                  GPU_ATTACHMENT_WRITE,
                                  GPU_ATTACHMENT_WRITE,
                                  GPU_ATTACHMENT_WRITE,
                                  GPU_ATTACHMENT_WRITE});
  /* G-buffer. */
  inst.gbuffer.bind_optional_layers(gbuffer_ps_);
  /* RenderPasses & AOVs. */
  gbuffer_ps_.bind_image(RBUFS_COLOR_SLOT, &inst.render_buffers.rp_color_tx);
  gbuffer_ps_.bind_image(RBUFS_VALUE_SLOT, &inst.render_buffers.rp_value_tx);
  /* Cryptomatte. */
  gbuffer_ps_.bind_image(RBUFS_CRYPTOMATTE_SLOT, &inst.render_buffers.cryptomatte_tx);
  /* Storage Buffer. */
  /* Textures. */
  gbuffer_ps_.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst.pipelines.utility_tx);

  gbuffer_ps_.bind_resources(inst.uniform_data);
  gbuffer_ps_.bind_resources(inst.sampling);
  gbuffer_ps_.bind_resources(inst.hiz_buffer.front);
  gbuffer_ps_.bind_resources(inst.cryptomatte);

  DRWState state = DRW_STATE_WRITE_COLOR | DRW_STATE_DEPTH_EQUAL | DRW_STATE_WRITE_STENCIL |
                   DRW_STATE_CLIP_CONTROL_UNIT_RANGE | DRW_STATE_STENCIL_ALWAYS;

  static constexpr const char *subpass_names[2 /*Hybrid*/][2 /*Raycast*/][2 /*DoubleSided*/] = {
      {{"Deferred.NoRaycast.SingleSided", "Deferred.NoRaycast.DoubleSided"},
       {"Deferred.Raycast.SingleSided", "Deferred.Raycast.DoubleSided"}},
      {{"Hybrid.NoRaycast.SingleSided", "Hybrid.NoRaycast.DoubleSided"},
       {"Hybrid.Raycast.SingleSided", "Hybrid.Raycast.DoubleSided"}}};

  for (bool hybrid : {false, true}) {
    for (bool raycast : {false, true}) {
      for (bool double_sided : {false, true}) {
        PassMain::Sub *&pass = gbuffer_subpasses_[hybrid][raycast][double_sided];
        pass = &gbuffer_ps_.sub(subpass_names[hybrid][raycast][double_sided]);
        pass->state_set(double_sided ? state : (state | DRW_STATE_CULL_BACK));
        if (hybrid) {
          pass->bind_resources(inst.lights);
          pass->bind_resources(inst.shadows);
          pass->bind_resources(inst.sphere_probes);
          pass->bind_resources(inst.volume_probes);
          if (is_probe_) {
            pass->bind_resources(inst.planar_probes.dummy_resources);
          }
          else {
            pass->bind_resources(inst.planar_probes);
          }
          pass->bind_texture(HIZ_PREVIOUS_LAYER_TEX_SLOT, &inst.hiz_buffer.back.ref_tx_);
          pass->bind_texture(RADIANCE_PREVIOUS_LAYER_TEX_SLOT, &radiance_behind_tx_);
        }
        if (raycast) {
          pass->bind_texture(RAYCAST_DEPTH_TEX_SLOT, &inst.render_buffers.raycast_depth_tx);
          pass->bind_texture(OBJECT_ID_TEX_SLOT, &inst.render_buffers.object_id_tx);
          pass->bind_texture(PREPASS_NORMAL_TEX_SLOT, &inst.render_buffers.prepass_normal_tx);
        }
      }
    }
  }

  closure_bits_ = CLOSURE_NONE;
  closure_count_ = 0;
  radiance_behind_tx_ = nullptr;
}

void DeferredLayer::begin_sync()
{
  /* Make alpha hash scale sub-pixel so that it converges to a noise free image.
   * If there is motion, use pixel scale for stability. */
  bool alpha_hash_subpixel_scale = !inst_.is_viewport() || !inst_.velocity.camera_has_motion();
  inst_.pipelines.data.alpha_hash_scale = alpha_hash_subpixel_scale ? 0.1f : 1.0f;

  prepass_.init(DRW_STATE_WRITE_STENCIL | DRW_STATE_STENCIL_ALWAYS,
                true,
                true,
                [](PassMain &pass) { pass.state_stencil(0xFFu, 0u, 0xFFu); });

  {
    gpu::Shader *sh = inst_.shaders.static_shader_get(DEFERRED_AOV_CLEAR);
    clear_aovs_ps_.init();
    clear_aovs_ps_.shader_set(sh);
    clear_aovs_ps_.state_set(DRW_STATE_WRITE_STENCIL | DRW_STATE_STENCIL_EQUAL);
    clear_aovs_ps_.bind_image("rp_color_img", &inst_.render_buffers.rp_color_tx);
    clear_aovs_ps_.bind_image("rp_value_img", &inst_.render_buffers.rp_value_tx);
    clear_aovs_ps_.bind_image("rp_cryptomatte_img", &inst_.render_buffers.cryptomatte_tx);
    clear_aovs_ps_.bind_resources(inst_.cryptomatte);
    clear_aovs_ps_.bind_resources(inst_.uniform_data);
    clear_aovs_ps_.state_stencil(0xFFu, 0x0u, 0xFFu);
  }

  this->gbuffer_pass_sync(inst_);
}

bool DeferredLayer::do_merge_direct_indirect_eval(const Instance &inst)
{
  return !inst.raytracing.use_raytracing();
}

bool DeferredLayer::do_modify_radiance(const Instance &inst)
{
  return inst.sampling.use_clamp_direct() || inst.sampling.use_clamp_indirect() ||
         inst.sampling.use_direct_scale() || inst.sampling.use_indirect_scale();
}

bool DeferredLayer::do_split_direct_indirect_radiance(const Instance &inst)
{
  return do_merge_direct_indirect_eval(inst) && do_modify_radiance(inst);
}

void DeferredLayer::end_sync(bool is_first_pass,
                             bool is_last_pass,
                             bool next_layer_has_transmission)
{
  prepass_.end_sync();

  const bool has_any_closure = closure_bits_ != 0;
  /* We need the feedback output in case of refraction in the next pass (see #126455). */
  const bool is_layer_refracted = (next_layer_has_transmission && has_any_closure);
  const bool has_transmit_closure = (closure_bits_ & (CLOSURE_REFRACTION | CLOSURE_TRANSLUCENT));
  const bool has_reflect_closure = (closure_bits_ & (CLOSURE_REFLECTION | CLOSURE_DIFFUSE));
  const bool has_transparent_shader_to_rgba = (closure_bits_ & CLOSURE_TRANSPARENCY) &&
                                              (closure_bits_ & CLOSURE_SHADER_TO_RGBA);
  use_raytracing_ = (has_transmit_closure || has_reflect_closure) &&
                    inst_.raytracing.use_raytracing();
  /* Is the radiance split for the combined pass. Must match what the light evaluation writes:
   * either ray-tracing writes the indirect radiance, or the light-probe evaluation does. */
  use_split_radiance_ = use_raytracing_ || do_split_direct_indirect_radiance(inst_);

  /* The first pass will never have any surfaces behind it. Nothing is refracted except the
   * environment. So in this case, disable tracing and fallback to probe. */
  use_screen_transmission_ = use_raytracing_ &&
                             (has_transmit_closure || has_transparent_shader_to_rgba) &&
                             !is_first_pass;
  use_screen_reflection_ = use_raytracing_ && has_reflect_closure;

  use_feedback_output_ = (use_raytracing_ || is_layer_refracted) &&
                         (!is_last_pass || use_screen_reflection_);

  /* Clear AOVs in case previous layers wrote to them. First pass always get clear buffer because
   * of #BackgroundPipeline::clear(). */
  if (inst_.film.aovs_info.color_len > 0 && !is_first_pass) {
    clear_aovs_ps_.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  }

  {
    RenderBuffersInfoData &rbuf_data = inst_.render_buffers.data;

    /* Add the stencil classification step at the end of the GBuffer pass. */
    {
      gpu::Shader *sh = inst_.shaders.static_shader_get(
          GPU_stencil_export_support() ? DEFERRED_TILE_CLASSIFY : DEFERRED_TILE_CLASSIFY_FALLBACK);
      PassMain::Sub &sub = gbuffer_ps_.sub("StencilClassify");
      sub.subpass_transition(GPU_ATTACHMENT_WRITE, /* Needed for depth test. */
                             {GPU_ATTACHMENT_IGNORE,
                              GPU_ATTACHMENT_READ, /* Header. */
                              GPU_ATTACHMENT_IGNORE,
                              GPU_ATTACHMENT_IGNORE,
                              GPU_ATTACHMENT_IGNORE});
      sub.shader_set(sh);
      if (GPU_stencil_classify_buffer_workaround()) {
        /* Binding any buffer to satisfy the binding. The buffer is not actually used. */
        sub.bind_ssbo("dummy_workaround_buf", &inst_.film.aovs_info);
      }
      sub.state_set(DRW_STATE_WRITE_STENCIL | DRW_STATE_STENCIL_ALWAYS);
      if (GPU_stencil_export_support()) {
        /* The shader sets the stencil directly in one full-screen pass. */
        sub.state_stencil(uint8_t(StencilBits::HEADER_BITS), /* Set by shader */ 0x0u, 0xFFu);
        sub.draw_procedural(GPU_PRIM_TRIS, 1, 3);
      }
      else {
        /* The shader cannot set the stencil directly. So we do one full-screen pass for each
         * stencil bit we need to set and accumulate the result. */
        auto set_bit = [&](StencilBits bit) {
          sub.push_constant("current_bit", int(bit));
          sub.state_stencil(uint8_t(bit), 0xFFu, 0xFFu);
          sub.draw_procedural(GPU_PRIM_TRIS, 1, 3);
        };

        if (closure_count_ > 0) {
          set_bit(StencilBits::CLOSURE_COUNT_0);
        }
        if (closure_count_ > 1) {
          set_bit(StencilBits::CLOSURE_COUNT_1);
        }
        if (closure_bits_ & CLOSURE_TRANSMISSION) {
          set_bit(StencilBits::TRANSMISSION);
        }
      }
    }

    {
      PassSimple &pass = eval_light_ps_;
      pass.init();

      /* TODO(fclem): Could also skip if no material uses thickness from shadow. */
      if (closure_bits_ & CLOSURE_TRANSMISSION) {
        PassSimple::Sub &sub = pass.sub("Eval.ThicknessFromShadow");
        sub.shader_set(inst_.shaders.static_shader_get(DEFERRED_THICKNESS_AMEND));
        sub.bind_resources(inst_.lights);
        sub.bind_resources(inst_.shadows);
        sub.bind_resources(inst_.hiz_buffer.front);
        sub.bind_resources(inst_.uniform_data);
        sub.bind_resources(inst_.sampling);
        sub.bind_texture("utility_tx", &inst_.pipelines.utility_tx);
        sub.bind_texture("gbuf_header_tx", &inst_.gbuffer.header_tx);
        sub.bind_image("gbuf_normal_img", &inst_.gbuffer.normal_tx);
        sub.state_set(DRW_STATE_WRITE_STENCIL | DRW_STATE_STENCIL_EQUAL);
        /* Render where there is transmission and the thickness from shadow bit is set. */
        uint8_t stencil_bits = uint8_t(StencilBits::TRANSMISSION) |
                               uint8_t(StencilBits::THICKNESS_FROM_SHADOW);
        sub.state_stencil(0x0u, stencil_bits, stencil_bits);
        sub.draw_procedural(GPU_PRIM_TRIS, 1, 3);
        sub.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);
      }
      {
        const bool use_transmission = (closure_bits_ & CLOSURE_TRANSMISSION) != 0;
        const bool use_split_indirect = do_split_direct_indirect_radiance(inst_);
        const bool use_lightprobe_eval = do_merge_direct_indirect_eval(inst_);
        PassSimple::Sub &sub = pass.sub("Eval.Light");
        /* Use depth test to reject background pixels which have not been stencil cleared. */
        /* WORKAROUND: Avoid rasterizer discard by enabling stencil write, but the shaders actually
         * use no fragment output. */
        sub.state_set(DRW_STATE_WRITE_STENCIL | DRW_STATE_STENCIL_EQUAL | DRW_STATE_DEPTH_LESS);
        sub.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
        sub.bind_image(RBUFS_COLOR_SLOT, &inst_.render_buffers.rp_color_tx);
        sub.bind_image(RBUFS_VALUE_SLOT, &inst_.render_buffers.rp_value_tx);
        const ShadowSceneData &shadow_scene = inst_.shadows.get_data();
        auto set_specialization_constants =
            [&](PassSimple::Sub &sub, gpu::Shader *sh, bool use_transmission) {
              sub.specialize_constant(sh, "render_pass_shadow_id", rbuf_data.shadow_id);
              sub.specialize_constant(sh, "use_split_indirect", use_split_indirect);
              sub.specialize_constant(sh, "use_lightprobe_eval", use_lightprobe_eval);
              sub.specialize_constant(sh, "use_transmission", use_transmission);
              sub.specialize_constant(sh, "shadow_ray_count", &shadow_scene.ray_count);
              sub.specialize_constant(sh, "shadow_ray_step_count", &shadow_scene.step_count);
            };
        /* Submit the more costly ones first to avoid long tail in occupancy.
         * See page 78 of "SIGGRAPH 2023: Unreal Engine Substrate" by Hillaire & de Rousiers. */

        for (int i = min_ii(3, closure_count_) - 1; i >= 0; i--) {
          gpu::Shader *sh = inst_.shaders.static_shader_get(
              eShaderType(DEFERRED_LIGHT_SINGLE + i));
          set_specialization_constants(sub, sh, false);
          sub.shader_set(sh);
          sub.bind_image("direct_radiance_imgs", &direct_radiance_txs_);
          sub.bind_image("indirect_radiance_1_img", &indirect_result_.closures[0]);
          sub.bind_image("indirect_radiance_2_img", &indirect_result_.closures[1]);
          sub.bind_image("indirect_radiance_3_img", &indirect_result_.closures[2]);
          sub.bind_resources(inst_.uniform_data);
          sub.bind_resources(inst_.gbuffer);
          sub.bind_resources(inst_.lights);
          sub.bind_resources(inst_.shadows);
          sub.bind_resources(inst_.sampling);
          sub.bind_resources(inst_.hiz_buffer.front);
          sub.bind_resources(inst_.sphere_probes);
          sub.bind_resources(inst_.volume_probes);
          uint8_t compare_mask = uint8_t(StencilBits::CLOSURE_COUNT_0) |
                                 uint8_t(StencilBits::CLOSURE_COUNT_1) |
                                 uint8_t(StencilBits::TRANSMISSION);
          sub.state_stencil(0x0u, i + 1, compare_mask);
          sub.draw_procedural(GPU_PRIM_TRIS, 1, 3);
          sub.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);
          if (use_transmission) {
            /* Separate pass for transmission BSDF as their evaluation is quite costly. */
            set_specialization_constants(sub, sh, true);
            sub.shader_set(sh);
            sub.state_stencil(0x0u, (i + 1) | uint8_t(StencilBits::TRANSMISSION), compare_mask);
            sub.draw_procedural(GPU_PRIM_TRIS, 1, 3);
            sub.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);
          }
        }
      }
    }
    {
      PassSimple &pass = combine_ps_;
      pass.init();
      gpu::Shader *sh = inst_.shaders.static_shader_get(DEFERRED_COMBINE);
      /* TODO(fclem): Could specialize directly with the pass index but this would break it for
       * OpenGL and Vulkan implementation which aren't fully supporting the specialize
       * constant. */
      pass.specialize_constant(sh,
                               "render_pass_diffuse_light_enabled",
                               (rbuf_data.diffuse_light_id != -1) ||
                                   (rbuf_data.diffuse_color_id != -1));
      pass.specialize_constant(sh,
                               "render_pass_specular_light_enabled",
                               (rbuf_data.specular_light_id != -1) ||
                                   (rbuf_data.specular_color_id != -1));
      pass.specialize_constant(sh, "use_split_radiance", use_split_radiance_);
      pass.specialize_constant(
          sh, "use_radiance_feedback", use_feedback_output_ && do_modify_radiance(inst_));
      pass.specialize_constant(sh, "render_pass_normal_enabled", rbuf_data.normal_id != -1);
      pass.specialize_constant(sh, "render_pass_position_enabled", rbuf_data.position_id != -1);
      pass.specialize_constant(
          sh, "render_passes_denoising_depth_enabled", rbuf_data.denoising_depth_id != -1);
      pass.specialize_constant(
          sh, "render_passes_denoising_normal_enabled", rbuf_data.denoising_normal_id != -1);
      pass.specialize_constant(
          sh, "render_passes_denoising_roughness_enabled", rbuf_data.denoising_roughness_id != -1);
      pass.specialize_constant(sh,
                               "render_passes_denoising_diffuse_albedo_enabled",
                               rbuf_data.denoising_diffuse_albedo_id != -1);
      pass.specialize_constant(sh,
                               "render_passes_denoising_specular_albedo_enabled",
                               rbuf_data.denoising_specular_albedo_id != -1);
      pass.specialize_constant(sh,
                               "use_albedo_roughness_weighting",
                               (inst_.view_layer->eevee.denoising_pass_flags &
                                EEVEE_DENOISING_PASS_USE_ALBEDO_ROUGHNESS_WEIGHTING) != 0);
      pass.shader_set(sh);
      /* Use stencil test to reject pixels not written by this layer. */
      pass.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_BLEND_ADD_FULL | DRW_STATE_STENCIL_NEQUAL);
      /* Render where stencil is not 0. */
      pass.state_stencil(0x0u, 0x0u, uint8_t(StencilBits::HEADER_BITS));
      pass.bind_texture("direct_radiance_txs", &direct_radiance_txs_);
      pass.bind_texture("indirect_radiance_1_tx", &indirect_result_.closures[0]);
      pass.bind_texture("indirect_radiance_2_tx", &indirect_result_.closures[1]);
      pass.bind_texture("indirect_radiance_3_tx", &indirect_result_.closures[2]);
      pass.bind_image(RBUFS_COLOR_SLOT, &inst_.render_buffers.rp_color_tx);
      pass.bind_image(RBUFS_VALUE_SLOT, &inst_.render_buffers.rp_value_tx);
      pass.bind_image("radiance_feedback_img", &radiance_feedback_tx_);
      pass.bind_resources(inst_.gbuffer);
      pass.bind_resources(inst_.uniform_data);
      pass.bind_resources(inst_.hiz_buffer.front);
      pass.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
      pass.draw_procedural(GPU_PRIM_TRIS, 1, 3);
    }
  }
}

PassMain::Sub *DeferredLayer::prepass_add(blender::Material *blender_mat,
                                          GPUMaterial *gpumat,
                                          bool has_motion,
                                          bool hide_from_raycast)
{
  return prepass_.add(blender_mat, gpumat, has_motion, hide_from_raycast);
}

PassMain::Sub *DeferredLayer::material_add(blender::Material *blender_mat, GPUMaterial *gpumat)
{
  eClosureBits closure_bits = shader_closure_bits_from_flag(gpumat);
  if (closure_bits == eClosureBits(0)) {
    /* Fix the case where there is no active closure in the shader.
     * In this case we force the evaluation of emission to avoid disabling the entire layer by
     * accident, see #126459. */
    closure_bits |= CLOSURE_EMISSION;
  }
  closure_bits_ |= closure_bits;
  closure_count_ = max_ii(closure_count_, count_bits_i(closure_bits));

  PassMain::Sub *pass = get_gbuffer_subpass(blender_mat, gpumat);
  PassMain::Sub *material_pass = &pass->sub(GPU_material_get_name(gpumat));
  /* Set stencil for some deferred specialized shaders. */
  uint8_t material_stencil_bits = 0u;
  if (blender_mat->blend_flag & MA_BL_THICKNESS_FROM_SHADOW) {
    material_stencil_bits |= uint8_t(StencilBits::THICKNESS_FROM_SHADOW);
  }
  /* We use this opportunity to clear the stencil bits. The undefined areas are discarded using the
   * gbuf header value. */
  material_pass->state_stencil(0xFFu, material_stencil_bits, 0xFFu);

  return material_pass;
}

gpu::Texture *DeferredLayer::render(View &render_view,
                                    Framebuffer &prepass_fb,
                                    Framebuffer &prepass_hide_from_raycast_fb,
                                    Framebuffer &combined_fb,
                                    Framebuffer &gbuffer_fb,
                                    int2 extent,
                                    RayTraceBuffer &rt_buffer,
                                    gpu::Texture *radiance_behind_tx)
{
  if (closure_count_ == 0) {
    return radiance_behind_tx;
  }

  radiance_behind_tx_ = radiance_behind_tx ? radiance_behind_tx : dummy_black;

  RenderBuffers &rb = inst_.render_buffers;

  constexpr eGPUTextureUsage usage_read = GPU_TEXTURE_USAGE_SHADER_READ;
  constexpr eGPUTextureUsage usage_write = GPU_TEXTURE_USAGE_SHADER_WRITE;
  constexpr eGPUTextureUsage usage_rw = usage_read | usage_write;

  if (use_screen_transmission_) {
    /* Update for refraction. */
    inst_.hiz_buffer.update();
  }

  GPU_framebuffer_bind(prepass_fb);
  /* Clear stencil buffer so that prepass can tag it. Then draw a full-screen triangle that will
   * clear AOVs for all the pixels touched by this layer. */
  GPU_framebuffer_clear_stencil(prepass_fb, 0xFFu);
  prepass_.render(render_view, prepass_hide_from_raycast_fb, rb.depth_tx, true);
  if (!clear_aovs_ps_.is_empty()) {
    inst_.manager->submit(clear_aovs_ps_);
  }

  inst_.hiz_buffer.swap_layer();
  /* Update for lighting pass or AO node. */
  inst_.hiz_buffer.update();

  inst_.volume_probes.set_view(render_view);
  inst_.sphere_probes.set_view(render_view);
  inst_.shadows.render(render_view, extent);

  inst_.gbuffer.bind(gbuffer_fb);
  inst_.manager->submit(gbuffer_ps_, render_view);

  /* Only three layers of closures are ever written,. */
  direct_radiance_txs_.acquire_2d_array(
      extent, min_ii(closure_count_, 3), gpu::TextureFormat::DEFERRED_RADIANCE_FORMAT, usage_rw);
  direct_radiance_txs_.ensure_layer_views();

  if (use_raytracing_) {
    indirect_result_ = inst_.raytracing.render(
        rt_buffer, radiance_behind_tx, closure_bits_, render_view);
  }
  else if (use_split_radiance_) {
    indirect_result_ = inst_.raytracing.alloc_only(rt_buffer);
  }
  else {
    indirect_result_ = inst_.raytracing.alloc_dummy(rt_buffer);
  }

  GPU_framebuffer_bind(combined_fb);
  inst_.manager->submit(eval_light_ps_, render_view);

  inst_.subsurface.render(
      direct_radiance_txs_, indirect_result_.closures[0], closure_bits_, render_view);

  radiance_feedback_tx_ = rt_buffer.feedback_ensure(!use_feedback_output_, extent);

  const bool modify_radiance = do_modify_radiance(inst_);

  if (use_feedback_output_ && modify_radiance) {
    /* We need to do a copy before the combine pass (otherwise we have a dependency issue) to save
     * the emission and the previous layer's radiance. */
    GPU_texture_copy(radiance_feedback_tx_, rb.combined_tx);
  }

  GPU_framebuffer_bind(combined_fb);
  inst_.manager->submit(combine_ps_, render_view);

  if (use_feedback_output_ && !modify_radiance) {
    /* We skip writing the radiance during the combine pass. Do a simple fast copy. */
    GPU_texture_copy(radiance_feedback_tx_, rb.combined_tx);
  }

  indirect_result_.release();
  direct_radiance_txs_.release();

  inst_.pipelines.deferred.debug_draw(render_view, combined_fb);

  return use_feedback_output_ ? radiance_feedback_tx_ : nullptr;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Deferred Pipeline
 *
 * Closure data are written to intermediate buffer allowing screen space processing.
 * \{ */

void DeferredPipeline::begin_sync()
{
  opaque_layer_.begin_sync();
  refraction_layer_.begin_sync();
}

void DeferredPipeline::end_sync()
{
  Instance &inst = opaque_layer_.inst_;

  opaque_layer_.end_sync(true, refraction_layer_.is_empty(), refraction_layer_.has_transmission());
  refraction_layer_.end_sync(opaque_layer_.is_empty(), true, false);

  inst.pipelines.data.gbuffer_additional_data_layer_id = this->normal_layer_count() - 1;

  debug_pass_sync();
}

void DeferredPipeline::debug_pass_sync()
{
  Instance &inst = opaque_layer_.inst_;
  if (!ELEM(inst.debug_mode,
            eDebugMode::DEBUG_GBUFFER_EVALUATION,
            eDebugMode::DEBUG_GBUFFER_STORAGE))
  {
    return;
  }

  PassSimple &pass = debug_draw_ps_;
  pass.init();
  pass.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_BLEND_CUSTOM);
  pass.shader_set(inst.shaders.static_shader_get(DEBUG_GBUFFER));
  pass.push_constant("debug_mode", int(inst.debug_mode));
  pass.bind_resources(inst.gbuffer);
  pass.draw_procedural(GPU_PRIM_TRIS, 1, 3);
}

void DeferredPipeline::debug_draw(draw::View &view, gpu::FrameBuffer *combined_fb)
{
  Instance &inst = opaque_layer_.inst_;
  if (!ELEM(inst.debug_mode,
            eDebugMode::DEBUG_GBUFFER_EVALUATION,
            eDebugMode::DEBUG_GBUFFER_STORAGE))
  {
    return;
  }

  switch (inst.debug_mode) {
    case eDebugMode::DEBUG_GBUFFER_EVALUATION:
      inst.info_append("Debug Mode: Deferred Lighting Cost");
      break;
    case eDebugMode::DEBUG_GBUFFER_STORAGE:
      inst.info_append("Debug Mode: Gbuffer Storage Cost");
      break;
    default:
      /* Nothing to display. */
      return;
  }

  GPU_framebuffer_bind(combined_fb);
  inst.manager->submit(debug_draw_ps_, view);
}

PassMain::Sub *DeferredPipeline::prepass_add(blender::Material *blender_mat,
                                             GPUMaterial *gpumat,
                                             bool has_motion,
                                             bool hide_from_raycast)
{
  if (blender_mat->blend_flag & MA_BL_SS_REFRACTION) {
    return refraction_layer_.prepass_add(blender_mat, gpumat, has_motion, hide_from_raycast);
  }
  return opaque_layer_.prepass_add(blender_mat, gpumat, has_motion, hide_from_raycast);
}

PassMain::Sub *DeferredPipeline::material_add(blender::Material *blender_mat, GPUMaterial *gpumat)
{
  if (blender_mat->blend_flag & MA_BL_SS_REFRACTION) {
    return refraction_layer_.material_add(blender_mat, gpumat);
  }
  return opaque_layer_.material_add(blender_mat, gpumat);
}

void DeferredPipeline::render(View & /*main_view*/,
                              View &render_view,
                              Framebuffer &prepass_fb,
                              Framebuffer &prepass_hide_from_raycast_fb,
                              Framebuffer &combined_fb,
                              Framebuffer &gbuffer_fb,
                              int2 extent,
                              RayTraceBuffer &rt_buffer_opaque_layer,
                              RayTraceBuffer &rt_buffer_refract_layer)
{
  gpu::Texture *feedback_tx = nullptr;

  GPU_debug_group_begin("Deferred.Opaque");
  feedback_tx = opaque_layer_.render(render_view,
                                     prepass_fb,
                                     prepass_hide_from_raycast_fb,
                                     combined_fb,
                                     gbuffer_fb,
                                     extent,
                                     rt_buffer_opaque_layer,
                                     feedback_tx);
  GPU_debug_group_end();

  GPU_debug_group_begin("Deferred.Refract");
  feedback_tx = refraction_layer_.render(render_view,
                                         prepass_fb,
                                         prepass_hide_from_raycast_fb,
                                         combined_fb,
                                         gbuffer_fb,
                                         extent,
                                         rt_buffer_refract_layer,
                                         feedback_tx);
  GPU_debug_group_end();
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Volume Layer
 *
 * \{ */

void VolumeLayer::sync()
{
  object_bounds_.clear();
  combined_screen_bounds_ = std::nullopt;
  use_hit_list = false;
  is_empty = true;
  finalized = false;
  has_scatter = false;
  has_absorption = false;

  draw::PassMain &layer_pass = volume_layer_ps_;
  layer_pass.init();
  layer_pass.clear_stencil(0x0u);
  {
    PassMain::Sub &pass = layer_pass.sub("occupancy_ps");
    /* Always double sided to let all fragments be invoked. */
    pass.state_set(DRW_STATE_WRITE_DEPTH);
    pass.bind_resources(inst_.uniform_data);
    pass.bind_resources(inst_.volume.occupancy);
    pass.bind_resources(inst_.sampling);
    occupancy_ps_ = &pass;
  }
  {
    PassMain::Sub &pass = layer_pass.sub("material_ps");
    /* Double sided with stencil equal to ensure only one fragment is invoked per pixel. */
    pass.state_set(DRW_STATE_WRITE_STENCIL | DRW_STATE_STENCIL_NEQUAL);
    pass.state_stencil(0x1u, 0x1u, 0x1u);
    pass.barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);
    pass.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
    pass.bind_resources(inst_.uniform_data);
    pass.bind_resources(inst_.volume.properties);
    pass.bind_resources(inst_.sampling);
    material_ps_ = &pass;
  }
}

PassMain::Sub *VolumeLayer::occupancy_add(const Object *ob,
                                          const blender::Material *blender_mat,
                                          GPUMaterial *gpumat)
{
  BLI_assert_msg((ob->type == OB_VOLUME) || GPU_material_has_volume_output(gpumat),
                 "Only volume material should be added here");
  bool use_fast_occupancy = (ob->type == OB_VOLUME) ||
                            (blender_mat->volume_intersection_method == MA_VOLUME_ISECT_FAST);
  use_hit_list |= !use_fast_occupancy;
  is_empty = false;

  PassMain::Sub *pass = &occupancy_ps_->sub(GPU_material_get_name(gpumat));
  pass->material_set(*inst_.manager, gpumat, true, inst_.anisotropic_filtering);
  pass->push_constant("use_fast_method", use_fast_occupancy);
  return pass;
}

PassMain::Sub *VolumeLayer::material_add(const Object *ob,
                                         const blender::Material * /*blender_mat*/,
                                         GPUMaterial *gpumat)
{
  BLI_assert_msg((ob->type == OB_VOLUME) || GPU_material_has_volume_output(gpumat),
                 "Only volume material should be added here");
  UNUSED_VARS_NDEBUG(ob);

  PassMain::Sub *pass = &material_ps_->sub(GPU_material_get_name(gpumat));
  pass->material_set(*inst_.manager, gpumat, true, inst_.anisotropic_filtering);
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_VOLUME_SCATTER)) {
    has_scatter = true;
  }
  if (GPU_material_flag_get(gpumat, GPU_MATFLAG_VOLUME_ABSORPTION)) {
    has_absorption = true;
  }
  return pass;
}

bool VolumeLayer::bounds_overlaps(const VolumeObjectBounds &object_bounds) const
{
  /* First check the biggest area. */
  if (bounds::intersect(object_bounds.screen_bounds, combined_screen_bounds_)) {
    return true;
  }
  /* Check against individual bounds to try to squeeze the new object between them. */
  for (const std::optional<Bounds<float2>> &other_aabb : object_bounds_) {
    if (bounds::intersect(object_bounds.screen_bounds, other_aabb)) {
      return true;
    }
  }
  return false;
}

void VolumeLayer::add_object_bound(const VolumeObjectBounds &object_bounds)
{
  object_bounds_.append(object_bounds.screen_bounds);
  combined_screen_bounds_ = bounds::merge(combined_screen_bounds_, object_bounds.screen_bounds);
}

void VolumeLayer::render(View &view, Texture &occupancy_tx)
{
  if (is_empty) {
    return;
  }
  if (finalized == false) {
    finalized = true;
    if (use_hit_list) {
      /* Add resolve pass only when needed. Insert after occupancy, before material pass. */
      occupancy_ps_->shader_set(inst_.shaders.static_shader_get(VOLUME_OCCUPANCY_CONVERT));
      occupancy_ps_->barrier(GPU_BARRIER_SHADER_IMAGE_ACCESS);
      occupancy_ps_->draw_procedural(GPU_PRIM_TRIS, 1, 3);
    }
  }
  /* TODO(fclem): Move this clear inside the render pass. */
  occupancy_tx.clear(uint4(0u));
  inst_.manager->submit(volume_layer_ps_, view);
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Volume Pipeline
 * \{ */

void VolumePipeline::sync()
{
  object_integration_range_ = std::nullopt;
  has_scatter_ = false;
  has_absorption_ = false;
  for (auto &layer : layers_) {
    layer->sync();
  }
}

void VolumePipeline::render(View &view, Texture &occupancy_tx)
{
  for (auto &layer : layers_) {
    layer->render(view, occupancy_tx);
  }
}

VolumeObjectBounds::VolumeObjectBounds(const Camera &camera,
                                       const ObjectHandle &ob_handle,
                                       int instance_index)
{
  /* TODO(fclem): For panoramic camera, we will have to do this check for each cube-face. */
  const float4x4 &view_matrix = camera.data_get().viewmat;
  /* Note in practice we only care about the projection type since we only care about 2D overlap,
   * and this is independent of FOV. */
  const float4x4 &projection_matrix = camera.data_get().winmat;

  const Bounds<float3> bounds =
      BKE_object_boundbox_get(ob_handle.object).value_or(Bounds(float3(0.0f)));

  const std::array<float3, 8> corners = bounds::corners(bounds);

  screen_bounds = std::nullopt;
  z_range = std::nullopt;

  for (const float3 &l_corner : corners) {
    float3 ws_corner = math::transform_point(ob_handle.object_to_world(instance_index), l_corner);
    /* Split view and projection for precision. */
    float3 vs_corner = math::transform_point(view_matrix, ws_corner);
    float3 ss_corner = math::project_point(projection_matrix, vs_corner);

    z_range = bounds::min_max(z_range, vs_corner.z);
    if (camera.is_perspective() && vs_corner.z >= 1.0e-8f) {
      /* If the object is crossing the z=0 plane, we can't determine its 2D bounds easily.
       * In this case, consider the object covering the whole screen.
       * Still continue the loop for the Z range. */
      screen_bounds = Bounds<float2>(float2(-1.0f), float2(1.0f));
    }
    else {
      screen_bounds = bounds::min_max(screen_bounds, ss_corner.xy());
    }
  }
}

VolumeLayer *VolumePipeline::register_and_get_layer(const VolumeObjectBounds &object_bounds)
{
  if (math::reduce_max(object_bounds.screen_bounds->size()) < 1e-5) {
    /* WORKAROUND(fclem): Fixes an issue with 0 scaled object (see #132889).
     * Is likely to be an issue somewhere else in the pipeline but it is hard to find. */
    return nullptr;
  }

  object_integration_range_ = bounds::merge(object_integration_range_, object_bounds.z_range);

  /* Do linear search in all layers in order. This can be optimized. */
  for (auto &layer : layers_) {
    if (!layer->bounds_overlaps(object_bounds)) {
      layer->add_object_bound(object_bounds);
      return layer.get();
    }
  }
  /* No non-overlapping layer found. Create new one. */
  int64_t index = layers_.append_and_get_index(std::make_unique<VolumeLayer>(inst_));
  (*layers_[index]).add_object_bound(object_bounds);
  return layers_[index].get();
}

std::optional<Bounds<float>> VolumePipeline::object_integration_range() const
{
  return object_integration_range_;
}

bool VolumePipeline::use_hit_list() const
{
  for (const auto &layer : layers_) {
    if (layer->use_hit_list) {
      return true;
    }
  }
  return false;
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Deferred Probe Pipeline
 *
 * Closure data are written to intermediate buffer allowing screen space processing.
 * \{ */

void DeferredProbePipeline::begin_sync()
{
  opaque_layer_.prepass_.init({}, false);

  opaque_layer_.gbuffer_pass_sync(inst_);
}

void DeferredProbePipeline::end_sync()
{
  opaque_layer_.prepass_.end_sync();
  if (!opaque_layer_.gbuffer_ps_.is_empty()) {
    PassSimple &pass = eval_light_ps_;
    pass.init();
    /* Use depth test to reject background pixels. */
    pass.state_set(DRW_STATE_DEPTH_LESS | DRW_STATE_WRITE_COLOR | DRW_STATE_BLEND_ADD_FULL);
    pass.shader_set(inst_.shaders.static_shader_get(DEFERRED_CAPTURE_EVAL));
    pass.bind_image(RBUFS_COLOR_SLOT, &inst_.render_buffers.rp_color_tx);
    pass.bind_image(RBUFS_VALUE_SLOT, &inst_.render_buffers.rp_value_tx);
    pass.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
    pass.bind_resources(inst_.uniform_data);
    pass.bind_resources(inst_.gbuffer);
    pass.bind_resources(inst_.lights);
    pass.bind_resources(inst_.shadows);
    pass.bind_resources(inst_.sampling);
    pass.bind_resources(inst_.hiz_buffer.front);
    pass.bind_resources(inst_.volume_probes);
    pass.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
    pass.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  }
}

PassMain::Sub *DeferredProbePipeline::prepass_add(blender::Material *blender_mat,
                                                  GPUMaterial *gpumat,
                                                  bool hide_from_raycast)
{
  return opaque_layer_.prepass_.add(blender_mat, gpumat, false, hide_from_raycast);
}

PassMain::Sub *DeferredProbePipeline::material_add(blender::Material *blender_mat,
                                                   GPUMaterial *gpumat)
{
  eClosureBits closure_bits = shader_closure_bits_from_flag(gpumat);
  if (closure_bits == eClosureBits(0)) {
    /* Fix the case where there is no active closure in the shader.
     * In this case we force the evaluation of emission to avoid disabling the entire layer by
     * accident, see #126459. */
    closure_bits |= CLOSURE_EMISSION;
  }
  opaque_layer_.closure_bits_ |= closure_bits;
  opaque_layer_.closure_count_ = max_ii(opaque_layer_.closure_count_, count_bits_i(closure_bits));

  PassMain::Sub *pass = opaque_layer_.get_gbuffer_subpass(blender_mat, gpumat);
  return &pass->sub(GPU_material_get_name(gpumat));
}

void DeferredProbePipeline::render(View &view,
                                   Framebuffer &prepass_fb,
                                   Framebuffer &prepass_hide_from_raycast_fb,
                                   Framebuffer &combined_fb,
                                   Framebuffer &gbuffer_fb,
                                   int2 extent)
{
  GPU_debug_group_begin("Probe.Render");

  opaque_layer_.radiance_behind_tx_ = dummy_black;

  prepass_fb.bind();
  prepass_fb.clear_depth(inst_.film.depth.clear_value);
  prepass_fb.clear_color(float4(0.0f));
  opaque_layer_.prepass_.render(
      view, prepass_hide_from_raycast_fb, inst_.render_buffers.depth_tx, true);

  inst_.hiz_buffer.set_source(&inst_.render_buffers.depth_tx);
  inst_.hiz_buffer.update();

  inst_.lights.set_view(view, extent);
  inst_.shadows.render(view, extent);
  inst_.volume_probes.set_view(view);
  inst_.sphere_probes.set_view(view);

  /* Update for lighting pass. */
  inst_.hiz_buffer.update();

  inst_.gbuffer.bind(gbuffer_fb);
  inst_.manager->submit(opaque_layer_.gbuffer_ps_, view);

  combined_fb.bind();
  inst_.manager->submit(eval_light_ps_, view);

  GPU_debug_group_end();
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Deferred Planar Probe Pipeline
 *
 * \{ */

void PlanarProbePipeline::begin_sync()
{
  prepass_.init(DRW_STATE_NO_DRAW, false, true, [&](PassMain &pass) {
    pass.bind_ubo(CLIP_PLANE_BUF, inst_.planar_probes.world_clip_buf_);
  });

  this->gbuffer_pass_sync(inst_);

  closure_bits_ = CLOSURE_NONE;
  closure_count_ = 0;
}

void PlanarProbePipeline::end_sync()
{
  prepass_.end_sync();
  if (!gbuffer_ps_.is_empty()) {
    PassSimple &pass = eval_light_ps_;
    pass.init();
    pass.state_set(DRW_STATE_WRITE_COLOR | DRW_STATE_BLEND_ADD_FULL | DRW_STATE_DEPTH_LESS);
    pass.shader_set(inst_.shaders.static_shader_get(DEFERRED_PLANAR_EVAL));
    pass.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
    pass.bind_resources(inst_.uniform_data);
    pass.bind_resources(inst_.gbuffer);
    pass.bind_resources(inst_.lights);
    pass.bind_resources(inst_.shadows);
    pass.bind_resources(inst_.sampling);
    pass.bind_resources(inst_.hiz_buffer.front);
    pass.bind_resources(inst_.sphere_probes);
    pass.bind_resources(inst_.volume_probes);
    pass.barrier(GPU_BARRIER_TEXTURE_FETCH | GPU_BARRIER_SHADER_IMAGE_ACCESS);
    pass.draw_procedural(GPU_PRIM_TRIS, 1, 3);
  }
}

PassMain::Sub *PlanarProbePipeline::prepass_add(blender::Material *blender_mat,
                                                GPUMaterial *gpumat,
                                                bool hide_from_raycast)
{
  return prepass_.add(blender_mat, gpumat, false, hide_from_raycast);
}

PassMain::Sub *PlanarProbePipeline::material_add(blender::Material *blender_mat,
                                                 GPUMaterial *gpumat)
{
  eClosureBits closure_bits = shader_closure_bits_from_flag(gpumat);
  if (closure_bits == eClosureBits(0)) {
    /* Fix the case where there is no active closure in the shader.
     * In this case we force the evaluation of emission to avoid disabling the entire layer by
     * accident, see #126459. */
    closure_bits |= CLOSURE_EMISSION;
  }
  closure_bits_ |= closure_bits;
  closure_count_ = max_ii(closure_count_, count_bits_i(closure_bits));

  PassMain::Sub *pass = get_gbuffer_subpass(blender_mat, gpumat);
  return &pass->sub(GPU_material_get_name(gpumat));
}

void PlanarProbePipeline::render(View &view,
                                 gpu::Texture *depth_layer_tx,
                                 Framebuffer &prepass_fb,
                                 Framebuffer &prepass_hide_from_raycast_fb,
                                 Framebuffer &gbuffer_fb,
                                 Framebuffer &combined_fb,
                                 int2 extent)
{
  GPU_debug_group_begin("Planar.Capture");

  radiance_behind_tx_ = dummy_black_;

  inst_.pipelines.data.ray_type = RAY_TYPE_GLOSSY;
  inst_.uniform_data.pipeline.push_update();

  GPU_framebuffer_bind(prepass_fb);
  GPU_framebuffer_clear_depth(prepass_fb, inst_.film.depth.clear_value);
  prepass_.render(view, prepass_hide_from_raycast_fb, depth_layer_tx, true);

  /* TODO(fclem): This is the only place where we use the layer source to HiZ.
   * This is because the texture layer view is still a layer texture. */
  inst_.hiz_buffer.set_source(&depth_layer_tx, 0);
  inst_.hiz_buffer.update();

  inst_.lights.set_view(view, extent);
  inst_.shadows.render(view, extent);
  inst_.volume_probes.set_view(view);
  inst_.sphere_probes.set_view(view);

  inst_.gbuffer.bind(gbuffer_fb, true);
  inst_.manager->submit(gbuffer_ps_, view);

  GPU_framebuffer_bind(combined_fb);
  inst_.manager->submit(eval_light_ps_, view);

  inst_.pipelines.data.ray_type = RAY_TYPE_CAMERA;
  inst_.uniform_data.pipeline.push_update();

  GPU_debug_group_end();
}

/** \} */

/* -------------------------------------------------------------------- */
/** \name Capture Pipeline
 *
 * \{ */

void CapturePipeline::sync()
{
  surface_ps_.init();
  /* Surfel output is done using a SSBO, so no need for a fragment shader output color or depth. */
  /* WORKAROUND: Avoid rasterizer discard, but the shaders actually use no fragment output. */
  surface_ps_.state_set(DRW_STATE_WRITE_STENCIL);
  surface_ps_.framebuffer_set(&inst_.volume_probes.bake.empty_raster_fb_);

  surface_ps_.bind_ssbo(SURFEL_BUF_SLOT, &inst_.volume_probes.bake.surfels_buf_);
  surface_ps_.bind_ssbo(CAPTURE_BUF_SLOT, &inst_.volume_probes.bake.capture_info_buf_);

  surface_ps_.bind_texture(RBUFS_UTILITY_TEX_SLOT, inst_.pipelines.utility_tx);
  /* TODO(fclem): Remove. Bind to get the camera data,
   * but there should be no view dependent behavior during capture. */
  surface_ps_.bind_resources(inst_.uniform_data);
}

PassMain::Sub *CapturePipeline::surface_material_add(Object *ob,
                                                     blender::Material *blender_mat,
                                                     GPUMaterial *gpumat)
{
  if (pointcloud_is_gsplat(ob)) {
    /* GSplat objects are not currently supported by volume probe captures, so we do not sync. */
    return nullptr;
  }

  PassMain::Sub &sub_pass = surface_ps_.sub(GPU_material_get_name(gpumat));
  GPUPass *gpupass = GPU_material_get_pass(gpumat);
  sub_pass.shader_set(GPU_pass_shader_get(gpupass));
  sub_pass.push_constant("is_double_sided",
                         bool(blender_mat->blend_flag & MA_BL_LIGHTPROBE_VOLUME_DOUBLE_SIDED));
  return &sub_pass;
}

void CapturePipeline::render(View &view)
{
  inst_.manager->submit(surface_ps_, view);
}

/** \} */

}  // namespace blender::eevee
