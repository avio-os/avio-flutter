// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "impeller/display_list/canvas.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "display_list/dl_vertices.h"
#include "display_list/effects/color_filters/dl_blend_color_filter.h"
#include "display_list/effects/color_filters/dl_matrix_color_filter.h"
#include "display_list/effects/dl_color_filter.h"
#include "display_list/effects/dl_color_source.h"
#include "display_list/effects/dl_image_filter.h"
#include "display_list/image/dl_image.h"
#include "flutter/fml/logging.h"
#include "flutter/fml/trace_event.h"
#include "flutter/impeller/geometry/round_superellipse_param.h"
#include "impeller/base/validation.h"
#include "impeller/core/formats.h"
#include "impeller/display_list/backdrop_filter_support.h"
#include "impeller/display_list/color_filter.h"
#include "impeller/display_list/coverage_backdrop.h"
#include "impeller/display_list/coverage_classifier.h"
#include "impeller/display_list/dl_image_impeller.h"
#include "impeller/display_list/dl_vertices_geometry.h"
#include "impeller/display_list/image_filter.h"
#include "impeller/display_list/legacy_analytic_source.h"
#include "impeller/display_list/skia_conversions.h"
#include "impeller/entity/avio_coverage_region.h"
#include "impeller/entity/contents/atlas_contents.h"
#include "impeller/entity/contents/circle_contents.h"
#include "impeller/entity/contents/clip_contents.h"
#include "impeller/entity/contents/color_source_contents.h"
#include "impeller/entity/contents/complex_rse_contents.h"
#include "impeller/entity/contents/content_context.h"
#include "impeller/entity/contents/coverage_mask_contents.h"
#include "impeller/entity/contents/external_coverage_contents.h"
#include "impeller/entity/contents/filters/filter_contents.h"
#include "impeller/entity/contents/framebuffer_blend_contents.h"
#include "impeller/entity/contents/gradient_generator.h"
#include "impeller/entity/contents/shadow_vertices_contents.h"
#include "impeller/entity/contents/solid_color_contents.h"
#include "impeller/entity/contents/solid_rrect_blur_contents.h"
#include "impeller/entity/contents/solid_rsuperellipse_blur_contents.h"
#include "impeller/entity/contents/text_contents.h"
#include "impeller/entity/contents/text_shadow_cache.h"
#include "impeller/entity/contents/texture_contents.h"
#include "impeller/entity/contents/uber_sdf_contents.h"
#include "impeller/entity/contents/uber_sdf_parameters.h"
#include "impeller/entity/contents/vertices_contents.h"
#include "impeller/entity/geometry/arc_geometry.h"
#include "impeller/entity/geometry/circle_geometry.h"
#include "impeller/entity/geometry/cover_geometry.h"
#include "impeller/entity/geometry/coverage_geometry.h"
#include "impeller/entity/geometry/ellipse_geometry.h"
#include "impeller/entity/geometry/fill_path_geometry.h"
#include "impeller/entity/geometry/geometry.h"
#include "impeller/entity/geometry/line_geometry.h"
#include "impeller/entity/geometry/point_field_geometry.h"
#include "impeller/entity/geometry/rect_geometry.h"
#include "impeller/entity/geometry/shadow_path_geometry.h"
#include "impeller/entity/geometry/stroke_path_geometry.h"
#include "impeller/entity/geometry/uber_sdf_geometry.h"
#include "impeller/entity/save_layer_utils.h"
#include "impeller/geometry/color.h"
#include "impeller/geometry/constants.h"
#include "impeller/geometry/gradient.h"
#include "impeller/geometry/round_superellipse_param.h"
#include "impeller/geometry/rounding_radii.h"
#include "impeller/geometry/rstransform.h"
#include "impeller/geometry/scalar.h"
#include "impeller/geometry/vector.h"
#include "impeller/renderer/command_buffer.h"
#include "impeller/renderer/command_queue.h"

namespace impeller {

namespace {

constexpr Scalar kAntialiasPadding = 1.0f;

void RecordCoverageDraw(const ContentContext& renderer,
                        const Entity& entity,
                        const RenderPass& pass) {
  if (!renderer.UsesAvioCoverage() ||
      pass.GetSampleCount() != SampleCount::kCount4) {
    return;
  }
  const Rect bounds = Rect::MakeSize(pass.GetRenderTargetSize());
  const Rect coverage =
      entity.GetCoverage().value_or(bounds).IntersectionOrEmpty(bounds);
  const auto size = IRect::RoundOut(coverage).GetSize();
  const uint64_t area = size.IsEmpty() ? 0u
                                       : static_cast<uint64_t>(size.width) *
                                             static_cast<uint64_t>(size.height);
  renderer.GetContext()->RecordAvioCoverageDraw(
      AvioCoverageReason::kNativeColourIsland, area);
}

bool IsPipelineBlendOrMatrixFilter(const flutter::DlColorFilter* filter) {
  return filter->type() == flutter::DlColorFilterType::kMatrix ||
         (filter->type() == flutter::DlColorFilterType::kBlend &&
          filter->asBlend()->mode() <= Entity::kLastPipelineBlendMode);
}

static bool UseColorSourceContents(
    const std::shared_ptr<VerticesGeometry>& vertices,
    const Paint& paint) {
  // If there are no vertex color or texture coordinates. Or if there
  // are vertex coordinates but its just a color.
  if (vertices->HasVertexColors()) {
    return false;
  }
  if (vertices->HasTextureCoordinates() && !paint.color_source) {
    return true;
  }
  return !vertices->HasTextureCoordinates();
}

static void SetClipScissor(std::optional<Rect> clip_coverage,
                           RenderPass& pass,
                           Point global_pass_position) {
  // Clip cover/depth writes may affect the complement of the shape.
  pass.SetDrawCoverage(std::nullopt);
  // Set the scissor to the clip coverage area. We do this prior to rendering
  // the clip itself and all its contents.
  IRect32 scissor;
  if (clip_coverage.has_value()) {
    clip_coverage = clip_coverage->Shift(-global_pass_position);
    scissor = IRect32::RoundOut(clip_coverage.value());
    // The scissor rect must not exceed the size of the render target.
    scissor =
        scissor.Intersection(IRect32::MakeSize(pass.GetRenderTargetSize()))
            .value_or(IRect32());
  }
  pass.SetScissor(scissor);
}

static void ApplyFramebufferBlend(Entity& entity) {
  auto src_contents = entity.GetContents();
  auto contents = std::make_shared<FramebufferBlendContents>();
  contents->SetChildContents(src_contents);
  contents->SetBlendMode(entity.GetBlendMode());
  entity.SetContents(std::move(contents));
  entity.SetBlendMode(BlendMode::kSrc);
}

/// @brief Create the subpass restore contents, appling any filters or opacity
///        from the provided paint object.
static std::shared_ptr<Contents> CreateContentsForSubpassTarget(
    const ContentContext& renderer,
    const Paint& paint,
    const RenderTarget& target,
    const Matrix& effect_transform) {
  const auto snapshot = Snapshot::FromRenderTarget(target, Matrix{});
  const Rect source = snapshot.GetTextureRect();
  auto contents = TextureContents::MakeRect(source);
  contents->SetTexture(snapshot.texture);
  contents->SetResourceOwner(snapshot.resource_owner);
  contents->SetLabel("Subpass");
  contents->SetSourceRect(source);
  contents->SetOpacity(paint.color.alpha);
  contents->SetDeferApplyingOpacity(true);

  Paint filter_paint = paint;
  if (!paint.image_filter && !paint.color_filter && !paint.invert_colors) {
    // A layer is already a resolved mask. Apply the transfer during its
    // normal restore draw instead of allocating a second offscreen.
    contents->SetCoverageMode(paint.coverage_mode);
    filter_paint.coverage_mode = flutter::DlCoverageMode::kPlatformDefault;
  }
  return filter_paint.WithFiltersForSubpassTarget(renderer, std::move(contents),
                                                  effect_transform);
}

static const constexpr RenderTarget::AttachmentConfig kDefaultStencilConfig =
    RenderTarget::AttachmentConfig{
        .storage_mode = StorageMode::kDeviceTransient,
        .load_action = LoadAction::kDontCare,
        .store_action = StoreAction::kDontCare,
    };

static std::unique_ptr<EntityPassTarget> CreateRenderTarget(
    ContentContext& renderer,
    ISize size,
    const Color& clear_color) {
  const std::shared_ptr<Context>& context = renderer.GetContext();

  /// All of the load/store actions are managed by `InlinePassContext` when
  /// `RenderPasses` are created, so we just set them to `kDontCare` here.
  /// What's important is the `StorageMode` of the textures, which cannot be
  /// changed for the lifetime of the textures.
  ///
  /// `kDontCare` here is a statement that this code does not choose the load
  /// action, not a statement that the target's contents are disposable. These
  /// targets come from `RenderTargetCache`, which recycles textures within a
  /// frame, so a fresh one arrives holding the previous tenant's pixels.
  /// `InlinePassContext` must therefore clear the first pass over them; that
  /// is why it is constructed with `honor_declared_load_action=false`
  /// everywhere except the root pass over the caller's own render target.

  RenderTarget target;
  if (renderer.UsesAvioCoverage()) {
    const auto allocation =
        renderer.GetAvioCoverageRegion()->AcquireLayer(size);
    if (allocation.lease) {
      target = allocation.lease->GetRenderTarget();
      target.SetContentRect(allocation.lease->GetContentRect());
      target.SetResourceOwner(allocation.lease);
      auto color = target.GetColorAttachment(0u);
      color.clear_color = clear_color;
      color.load_action = LoadAction::kClear;
      color.store_action = StoreAction::kStore;
      target.SetColorAttachment(color, 0u);
    }
  } else if (context->GetCapabilities()->SupportsOffscreenMSAA()) {
    target = renderer.GetRenderTargetCache()->CreateOffscreenMSAA(
        /*context=*/*context,
        /*size=*/size,
        /*mip_count=*/1,
        /*label=*/"EntityPass",
        /*color_attachment_config=*/
        RenderTarget::AttachmentConfigMSAA{
            .storage_mode = StorageMode::kDeviceTransient,
            .resolve_storage_mode = StorageMode::kDevicePrivate,
            .load_action = LoadAction::kDontCare,
            .store_action = StoreAction::kMultisampleResolve,
            .clear_color = clear_color},
        /*stencil_attachment_config=*/kDefaultStencilConfig);
  } else {
    target = renderer.GetRenderTargetCache()->CreateOffscreen(
        *context,  // context
        size,      // size
        /*mip_count=*/1,
        "EntityPass",  // label
        RenderTarget::AttachmentConfig{
            .storage_mode = StorageMode::kDevicePrivate,
            .load_action = LoadAction::kDontCare,
            .store_action = StoreAction::kDontCare,
            .clear_color = clear_color,
        },                     // color_attachment_config
        kDefaultStencilConfig  //
    );
  }

  return std::make_unique<EntityPassTarget>(
      target,                                                           //
      renderer.GetDeviceCapabilities().SupportsReadFromResolve(),       //
      renderer.GetDeviceCapabilities().SupportsImplicitResolvingMSAA()  //
  );
}

}  // namespace

namespace canvas_internal {

// A shared backdrop keeps the exact completed prefix before the first card,
// rather than a pointer to the parent that will be painted again. The region
// bank owns physical storage; this immutable snapshot owns logical custody.
std::optional<Snapshot> CaptureCoverageBackdrop(
    const ContentContext& renderer,
    const RenderTarget& source,
    Rect required_input,
    const std::optional<Rect>& opaque_prefix) {
  const auto texture = source.GetRenderTargetTexture();
  if (!texture || !required_input.IsFinite()) {
    return std::nullopt;
  }
  const auto source_content = source.GetContentRect().value_or(
      IRect::MakeSize(source.GetRenderTargetSize()));
  const auto bounds = IRect::MakeSize(source_content.GetSize());
  const auto roi =
      IRect::RoundOut(required_input.Expand(1)).Intersection(bounds);
  if (!roi || roi->IsEmpty()) {
    return std::nullopt;
  }
  // Required input and the returned snapshot use logical parent coordinates.
  // Only native image access includes the source's physical content offset.
  const auto source_region = roi->Shift(source_content.GetOrigin());
  const auto allocation =
      renderer.GetAvioCoverageRegion()->AcquireLayer(roi->GetSize());
  if (!allocation.lease) {
    return std::nullopt;
  }
  const auto leased = allocation.lease->GetRenderTarget();
  RenderTarget destination;
  destination.SetColorAttachment(leased.GetColorAttachment(0), 0);
  destination.SetContentRect(allocation.lease->GetContentRect());
  destination.SetResourceOwner(allocation.lease);
  SamplerDescriptor sampler;
  sampler.min_filter = MinMagFilter::kNearest;
  sampler.mag_filter = MinMagFilter::kNearest;
  sampler.mip_filter = MipFilter::kBase;
  const auto commands = renderer.GetContext()->CreateCommandBuffer();
  const auto prepare = commands ? commands->CreateBlitPass() : nullptr;
  if (!prepare) {
    return std::nullopt;
  }
  if (!(texture->GetTextureDescriptor().usage & TextureUsage::kShaderRead)) {
    // Imported GLES roots are framebuffer attachments, not shader textures.
    // Freeze only the required prefix into an admitted, sampleable layer.
    // The native blit converts the wrapped FBO's logical Y coordinates.
    const auto copy_texture = destination.GetRenderTargetTexture();
    const auto content = allocation.lease->GetContentRect();
    if (renderer.GetContext()->GetBackendType() !=
            Context::BackendType::kOpenGLES ||
        !copy_texture || content.GetSize() != roi->GetSize() ||
        !IRect::MakeSize(copy_texture->GetSize()).Contains(content) ||
        texture->GetTextureDescriptor().sample_count != SampleCount::kCount1 ||
        copy_texture->GetTextureDescriptor().sample_count !=
            SampleCount::kCount1 ||
        texture->GetTextureDescriptor().format !=
            copy_texture->GetTextureDescriptor().format ||
        !prepare->TryRetainResource(source.GetResourceOwner()) ||
        !prepare->TryRetainResource(allocation.lease) ||
        !commands->TryRetainResource(source.GetResourceOwner()) ||
        !commands->TryRetainResource(allocation.lease)) {
      return std::nullopt;
    }
    // A warm physical image can exceed its logical content. Clear all of it
    // before the ROI copy so filter taps cannot read a previous lease's data.
    RenderTarget clear_target;
    auto clear_color = destination.GetColorAttachment(0);
    clear_color.load_action = LoadAction::kClear;
    clear_color.store_action = StoreAction::kStore;
    clear_color.clear_color = Color::BlackTransparent();
    clear_target.SetColorAttachment(clear_color, 0);
    clear_target.SetResourceOwner(allocation.lease);
    const auto clear = commands->CreateRenderPass(clear_target);
    if (!clear ||
        !prepare->AddCopy(texture, copy_texture, source_region,
                          content.GetOrigin(),
                          "Coverage framebuffer backdrop") ||
        !clear->EncodeCommands() || !prepare->EncodeCommands() ||
        !renderer.GetContext()
             ->GetCommandQueue()
             ->Submit({commands}, nullptr, /*block_on_schedule=*/false)
             .ok()) {
      return std::nullopt;
    }
    // The queued BlitPass owns the exact logical leases independently of the
    // command-buffer marker, including a failure to admit that later marker.
    // Consumption is not GPU completion: the selected target still exports
    // its real native completion before publication.
  } else {
    if (!prepare->ConvertTextureToShaderRead(texture) ||
        !prepare->EncodeCommands()) {
      return std::nullopt;
    }
    const auto pass = commands->CreateRenderPass(destination);
    if (!pass) {
      return std::nullopt;
    }
    auto contents = TextureContents::MakeRect(Rect::MakeSize(roi->GetSize()));
    contents->SetTexture(texture);
    contents->SetResourceOwner(source.GetResourceOwner());
    contents->SetSourceRect(Rect::Make(source_region));
    contents->SetStencilEnabled(false);
    contents->SetSamplerDescriptor(sampler);
    Entity entity;
    entity.SetBlendMode(BlendMode::kSrc);
    entity.SetContents(contents);
    if (!contents->Render(renderer, entity, *pass) || !pass->EncodeCommands() ||
        !renderer.GetContext()->EnqueueCommandBuffer(commands)) {
      return std::nullopt;
    }
  }
  auto snapshot = Snapshot::FromRenderTarget(
      destination, Matrix::MakeTranslation(Vector3(Point(roi->GetOrigin()))),
      sampler);
  snapshot.is_immutable_captured_backdrop = true;
  if (opaque_prefix) {
    const auto opaque = opaque_prefix->Intersection(Rect::Make(*roi));
    if (opaque) {
      snapshot.captured_opaque_texels =
          opaque->Shift(Point(allocation.lease->GetContentRect().GetOrigin()) -
                        Point(roi->GetOrigin()));
    }
  }
  return snapshot;
}

}  // namespace canvas_internal

namespace {

// The caller has ended the prefix pass. A sampleable attachment keeps its
// existing direct view; a framebuffer-only attachment must cross this owned
// copy boundary before any filter can bind it as a texture.
static std::optional<Snapshot> ReadableCoverageSnapshot(
    const ContentContext& renderer,
    const RenderTarget& source,
    const std::optional<Rect>& required_input,
    const Matrix& transform = Matrix()) {
  const auto texture = source.GetRenderTargetTexture();
  if (!texture) {
    return std::nullopt;
  }
  if (texture->GetTextureDescriptor().usage & TextureUsage::kShaderRead) {
    return Snapshot::FromRenderTarget(source, transform);
  }
  const auto bounds = Rect::MakeSize(
      source.GetContentRect()
          .value_or(IRect::MakeSize(source.GetRenderTargetSize()))
          .GetSize());
  const Rect needed =
      required_input && required_input->IsFinite() ? *required_input : bounds;
  auto snapshot = canvas_internal::CaptureCoverageBackdrop(
      renderer, source, needed, std::nullopt);
  if (snapshot) {
    snapshot->transform = transform * snapshot->transform;
  }
  return snapshot;
}

/// @brief  Expands the rectangle to satisfy a 1-device-pixel minimum size using
///         the given transform and scales alpha based on the ratio of local
///         areas when `scale_alpha` is true.
///
///         If the shape is scaled to zero under the transform or if its alpha
///         scales close to zero, an empty `Rect` is returned to indicate that
///         the shape is effectively invisible.
static std::pair<Rect, Color> ExpandRectToPixelMinimum(const Rect& rect,
                                                       const Color& color,
                                                       const Matrix& transform,
                                                       bool scale_alpha) {
  std::optional<Rect> expanded =
      rect.ExpandToMinTransformedSize({1.0f, 1.0f}, transform);
  if (!expanded) {
    // Rect is scaled to 0.
    return {Rect(), color};
  }

  // No alpha scaling needed.
  if (!scale_alpha) {
    return {expanded.value(), color};
  }

  // Scale alpha based on expanded ratio.
  Scalar alpha_scaling = rect.Area() / expanded->Area();
  if (alpha_scaling < kEhCloseEnough) {
    // Rect is effectively invisible.
    return {Rect(), color};
  }
  return {expanded.value(), color.WithAlpha(color.alpha * alpha_scaling)};
}

/// Whether `m` maps the plane by a similarity: a translation, rotation and
/// uniform scale, without perspective or shear. Mapping a gradient's
/// defining points through such a matrix maps its whole color field.
static bool IsSimilarity2D(const Matrix& m) {
  if (!m.IsAffine()) {
    return false;
  }
  const Scalar a = m.m[0];
  const Scalar b = m.m[1];
  const Scalar c = m.m[4];
  const Scalar d = m.m[5];
  const Scalar x_length_sq = a * a + b * b;
  const Scalar y_length_sq = c * c + d * d;
  const Scalar tolerance = kEhCloseEnough * std::max(x_length_sq, y_length_sq);
  return std::abs(a * c + b * d) <= tolerance &&
         std::abs(x_length_sq - y_length_sq) <= tolerance;
}

/// @brief  Creates UberSDF gradient parameters for a color source UberSDF
///         shades itself: linear and radial gradients whose local matrix,
///         combined with the inverse shape transform, is a similarity.
///
/// @return The parameters, or std::nullopt for any other color source, which
///         keeps the masked kSrcIn path.
static std::optional<UberSDFParameters::GradientParameters>
CreateUberSDFGradientParameters(const ContentContext& renderer,
                                const flutter::DlColorSource& color_source,
                                const std::optional<Matrix>& shape_transform) {
  if (!color_source.isGradient()) {
    return std::nullopt;
  }

  UberSDFParameters::GradientParameters gradient;
  std::vector<Color> colors;
  std::vector<float> stops;

  // UberSDF shades in the shape's local space. A shape transform maps that
  // space into canvas space, so the gradient maps back through its inverse.
  const Matrix inverted_shape_transform =
      shape_transform.has_value() ? shape_transform->Invert() : Matrix();

  if (color_source.type() == flutter::DlColorSourceType::kLinearGradient) {
    const auto* linear = color_source.asLinearGradient();
    FML_DCHECK(linear);
    const Matrix gradient_transform =
        inverted_shape_transform * linear->matrix();
    if (!IsSimilarity2D(gradient_transform)) {
      // Mapping the end points would not map the gradient's field.
      return std::nullopt;
    }
    Paint::ConvertStops(linear, colors, stops);
    gradient.type = UberSDFParameters::GradientParameters::Type::kLinear;
    gradient.start = gradient_transform * linear->start_point();
    gradient.end = gradient_transform * linear->end_point();
    gradient.tile_mode = static_cast<Entity::TileMode>(linear->tile_mode());
  } else if (color_source.type() ==
             flutter::DlColorSourceType::kRadialGradient) {
    const auto* radial = color_source.asRadialGradient();
    FML_DCHECK(radial);
    const Matrix gradient_transform =
        inverted_shape_transform * radial->matrix();
    if (!IsSimilarity2D(gradient_transform)) {
      // A non-uniform scale or shear makes an elliptical gradient.
      return std::nullopt;
    }
    const auto scales = gradient_transform.GetScales2D();
    if (!scales.has_value()) {
      return std::nullopt;
    }
    Paint::ConvertStops(radial, colors, stops);
    gradient.type = UberSDFParameters::GradientParameters::Type::kRadial;
    gradient.start = gradient_transform * radial->center();
    // For radial gradients, gradient.end.x stores the radius.
    gradient.end = Point(radial->radius() * scales->first, 0.0f);
    gradient.tile_mode = static_cast<Entity::TileMode>(radial->tile_mode());
  } else {
    // Conical and sweep gradients keep the masked path.
    return std::nullopt;
  }

  if (renderer.GetDeviceCapabilities().SupportsSSBO()) {
    gradient.colors = std::move(colors);
    gradient.stops = std::move(stops);
  } else {
    GradientData gradient_data = CreateGradientBuffer(colors, stops);
    std::shared_ptr<Texture> texture =
        CreateGradientTexture(gradient_data, renderer.GetContext());
    if (!texture) {
      return std::nullopt;
    }
    gradient.texture = std::move(texture);
  }
  return gradient;
}

}  // namespace

class Canvas::RRectBlurShape : public BlurShape {
 public:
  RRectBlurShape(const Rect& rect, Scalar corner_radius)
      : rect_(rect), corner_radius_(corner_radius) {}

  Rect GetBounds() const override { return rect_; }

  std::shared_ptr<SolidBlurContents> BuildBlurContent(Sigma sigma) override {
    auto contents = std::make_shared<SolidRRectBlurContents>();
    contents->SetSigma(sigma);
    contents->SetShape(rect_, corner_radius_);
    return contents;
  }

  const Geometry& BuildDrawGeometry() override {
    return geom_.emplace(rect_, Size(corner_radius_));
  }

 private:
  const Rect rect_;
  const Scalar corner_radius_;

  std::optional<RoundRectGeometry> geom_;  // optional stack allocation
};

class Canvas::RSuperellipseBlurShape : public BlurShape {
 public:
  RSuperellipseBlurShape(const Rect& rect, Scalar corner_radius)
      : rect_(rect), corner_radius_(corner_radius) {}

  Rect GetBounds() const override { return rect_; }

  std::shared_ptr<SolidBlurContents> BuildBlurContent(Sigma sigma) override {
    auto contents = std::make_shared<SolidRSuperellipseBlurContents>();
    contents->SetSigma(sigma);
    contents->SetShape(rect_, corner_radius_);
    return contents;
  }

  const Geometry& BuildDrawGeometry() override {
    return geom_.emplace(rect_, corner_radius_);
  }

 private:
  const Rect rect_;
  const Scalar corner_radius_;

  std::optional<RoundSuperellipseGeometry> geom_;  // optional stack allocation
};

class Canvas::PathBlurShape : public BlurShape {
 public:
  /// Construct a PathBlurShape from a path source, a set of shadow vertices
  /// (typically produced by ShadowPathGeometry) and the sigma that was used
  /// to generate the vertex mesh.
  ///
  /// The sigma was already used to generate the shadow vertices, so it is
  /// provided here only to make sure it matches the sigma we will see in
  /// our BuildBlurContent method.
  ///
  /// The source was used to generate the mesh and it might be used again
  /// for the SOLID mask operation so we save it here in case the mask
  /// rendering code calls our BuildDrawGeometry method. Its lifetime
  /// must survive the lifetime of this object, typically because the
  /// source object was stack allocated not long before this object is
  /// also being stack allocated.
  PathBlurShape(const PathSource& source [[clang::lifetimebound]],
                std::shared_ptr<ShadowVertices> shadow_vertices,
                Sigma sigma)
      : sigma_(sigma),
        source_(source),
        shadow_vertices_(std::move(shadow_vertices)) {}

  Rect GetBounds() const override {
    return shadow_vertices_->GetBounds().value_or(Rect());
  }

  std::shared_ptr<SolidBlurContents> BuildBlurContent(Sigma sigma) override {
    // We have to use the sigma to generate the mesh up front in order to
    // even know if we can perform the operation, but then the method that
    // actually uses our contents informs us of the sigma, but it's too
    // late to make use of it. Instead we remember what sigma we used and
    // make sure they match.
    FML_DCHECK(sigma_.sigma == sigma.sigma);
    return ShadowVerticesContents::Make(shadow_vertices_);
  }

  const Geometry& BuildDrawGeometry() override {
    return source_geometry_.emplace(source_);
  }

 private:
  const Sigma sigma_;
  const PathSource& source_;
  const std::shared_ptr<ShadowVertices> shadow_vertices_;

  // optional stack allocation - for BuildGeometry
  std::optional<FillPathFromSourceGeometry> source_geometry_;
};

Canvas::Canvas(ContentContext& renderer,
               const RenderTarget& render_target,
               bool is_onscreen,
               bool requires_readback)
    : renderer_(renderer),
      render_target_(render_target),
      is_onscreen_(is_onscreen),
      requires_readback_(requires_readback),
      clip_coverage_stack_(EntityPassClipStack(
          Rect::MakeSize(render_target.GetRenderTargetSize()))) {
  Initialize(std::nullopt);
  SetupRenderPass();
}

Canvas::Canvas(ContentContext& renderer,
               const RenderTarget& render_target,
               bool is_onscreen,
               bool requires_readback,
               Rect cull_rect)
    : renderer_(renderer),
      render_target_(render_target),
      is_onscreen_(is_onscreen),
      requires_readback_(requires_readback),
      clip_coverage_stack_(EntityPassClipStack(
          Rect::MakeSize(render_target.GetRenderTargetSize()))) {
  Initialize(cull_rect);
  SetupRenderPass();
}

Canvas::Canvas(ContentContext& renderer,
               const RenderTarget& render_target,
               bool is_onscreen,
               bool requires_readback,
               IRect32 cull_rect)
    : renderer_(renderer),
      render_target_(render_target),
      is_onscreen_(is_onscreen),
      requires_readback_(requires_readback),
      clip_coverage_stack_(EntityPassClipStack(
          Rect::MakeSize(render_target.GetRenderTargetSize()))) {
  Initialize(Rect::MakeLTRB(cull_rect.GetLeft(), cull_rect.GetTop(),
                            cull_rect.GetRight(), cull_rect.GetBottom()));
  SetupRenderPass();
}

Canvas::~Canvas() {
  // A replay that never reached EndReplay still returns its leases.
  if (render_target_scope_.has_value()) {
    renderer_.GetRenderTargetCache()->EndScope(*render_target_scope_);
  }
  if (avio_raster_frame_open_) {
    // A failed replay may still own recorded packets; release them before
    // ending logical region custody, without submitting a partial new pass.
    render_passes_.clear();
    renderer_.EndAvioRasterFrame();
  }
}

void Canvas::SetCoverageDisplayListPlan(
    std::shared_ptr<const CoverageDisplayListPlan> plan) {
  coverage_display_list_plan_ = std::move(plan);
  if (!renderer_.UsesAvioCoverage() || render_passes_.size() != 1) {
    return;
  }
  // Install the complete replay proof before the first pipeline observes the
  // pass's physical sample count. An individual image never splits a mixed
  // native4 painter-order segment into independently resolved edges.
  const bool direct = HasAvioDirect1xScopeProof();
  if (!render_passes_.front().GetInlinePassContext()->SetAvioDirect1xProof(
          direct)) {
    rendering_failed_ = true;
  }
}

bool Canvas::HasAvioDirect1xScopeProof() const {
  return !rendering_failed_ && renderer_.UsesAvioCoverage() &&
         render_passes_.size() == 1 && coverage_display_list_plan_ &&
         coverage_display_list_plan_->GetRoot().can_render_direct_1x &&
         (!coverage_display_list_plan_->GetRoot().requires_legacy_sdf ||
          renderer_.GetContext()->GetFlags().use_sdfs) &&
         renderer_.GetContext()
                 ->GetAvioAntialiasingConfig()
                 .continuous_requested_classes == 0 &&
         !transform_stack_.back().continuous_clip;
}

bool Canvas::UseLegacySdfSource(const Paint& paint) const {
  return SelectLegacyAnalyticSourceRoute(
             renderer_.GetContext()->GetAvioAntialiasingConfig(),
             renderer_.GetContext()->GetFlags().use_sdfs,
             IsCompatibleWithSDFRendering(paint),
             HasAvioDirect1xScopeProof()) !=
         LegacyAnalyticSourceRoute::kGeometry;
}

void Canvas::RetainSample4Clip(AvioSample4ClipNode node,
                               const CoverageClipDecision* decision,
                               RenderPass& pass) {
  auto& state = transform_stack_.back();
  auto descriptor = state.sample4_clip_complete
                        ? renderer_.AcquireAvioSample4Clip(state.sample4_clip)
                        : nullptr;
  const bool appended =
      descriptor &&
      (node.quad   ? descriptor->AppendQuad(*node.quad, node.operation)
       : node.mask ? descriptor->AppendMask(*node.mask, node.operation)
                   : node.geometry &&
                         descriptor->AppendGeometry(
                             *node.geometry, node.GetBounds(), node.operation));
  if (appended) {
    descriptor->logical_pass_size = pass.GetRenderTargetSize();
    auto& retained = descriptor->nodes[descriptor->count - 1];
    retained.clip_depth = node.clip_depth;
    if (node.coverage_proof_valid) {
      retained.SetCoverageProof(
          node.GetBounds(),
          std::span(node.full_coverage_pixels).first(node.full_coverage_count));
    }
    const auto segment_token = decision ? decision->segment_token : 0;
    descriptor->nodes[descriptor->count - 1].declaration_token = segment_token;
    bool exact_stack = decision &&
                       decision->stack_depth == descriptor->GetDepth() &&
                       decision->stack_depth <= decision->stack_tokens.size();
    size_t stack_index = 0;
    exact_stack =
        exact_stack && descriptor->ForEachNode([&](const auto& entry) {
          return entry.declaration_token ==
                 decision->stack_tokens[stack_index++];
        });
    descriptor->segment_token = segment_token;
    descriptor->strategy = decision ? decision->GetStrategy()
                                    : ClipCoverageStrategy::kFringeIsland;
    descriptor->no_external_fringe_correlation =
        exact_stack && decision->no_external_fringe_correlation;
    descriptor->all_draws_full_clip_geometry =
        exact_stack && decision->all_draws_full_clip_geometry;
    descriptor->all_sources_opaque =
        exact_stack && decision->all_sources_opaque;
    state.sample4_clip = std::move(descriptor);
  } else {
    // Keep the exact native clip-depth packets. Incomplete descriptors never
    // replace an unrepresented parent or a deeper logical clip stack.
    state.sample4_clip.reset();
    state.sample4_clip_complete = false;
  }
  pass.SetAvioSample4Clip(state.sample4_clip, state.sample4_clip_complete);
}

void Canvas::Initialize(std::optional<Rect> cull_rect) {
  initial_cull_rect_ = cull_rect;
  transform_stack_.emplace_back(CanvasStackEntry{
      .clip_depth = kMaxDepth,
  });
  FML_DCHECK(GetSaveCount() == 1u);
}

void Canvas::Reset() {
  current_depth_ = 0u;
  transform_stack_ = {};
}

void Canvas::Concat(const Matrix& transform) {
  transform_stack_.back().transform = GetCurrentTransform() * transform;
}

void Canvas::PreConcat(const Matrix& transform) {
  transform_stack_.back().transform = transform * GetCurrentTransform();
}

void Canvas::ResetTransform() {
  transform_stack_.back().transform = {};
}

void Canvas::Transform(const Matrix& transform) {
  Concat(transform);
}

const Matrix& Canvas::GetCurrentTransform() const {
  return transform_stack_.back().transform;
}

void Canvas::Translate(const Vector3& offset) {
  Concat(Matrix::MakeTranslation(offset));
}

void Canvas::Scale(const Vector2& scale) {
  Concat(Matrix::MakeScale(scale));
}

void Canvas::Scale(const Vector3& scale) {
  Concat(Matrix::MakeScale(scale));
}

void Canvas::Skew(Scalar sx, Scalar sy) {
  Concat(Matrix::MakeSkew(sx, sy));
}

void Canvas::Rotate(Radians radians) {
  Concat(Matrix::MakeRotationZ(radians));
}

Point Canvas::GetGlobalPassPosition() const {
  if (save_layer_state_.empty()) {
    return Point(0, 0);
  }
  return save_layer_state_.back().coverage.GetOrigin();
}

// clip depth of the previous save or 0.
size_t Canvas::GetClipHeightFloor() const {
  if (transform_stack_.size() > 1) {
    return transform_stack_[transform_stack_.size() - 2].clip_height;
  }
  return 0;
}

size_t Canvas::GetSaveCount() const {
  return transform_stack_.size();
}

bool Canvas::IsSkipping() const {
  return transform_stack_.back().skipping;
}

void Canvas::RestoreToCount(size_t count) {
  while (GetSaveCount() > count) {
    if (!Restore()) {
      return;
    }
  }
}

void Canvas::DrawPath(const flutter::DlPath& path, const Paint& paint) {
  if (IsShadowBlurDrawOperation(paint)) {
    if (AttemptDrawBlurredPathSource(path, paint)) {
      return;
    }
  }

  Entity entity;
  entity.SetTransform(GetCurrentTransform());
  entity.SetBlendMode(paint.blend_mode);

  if (paint.style == Paint::Style::kFill) {
    FillPathGeometry geom(path);
    AddRenderEntityWithFiltersToCurrentPass(entity, &geom, paint);
  } else {
    StrokePathGeometry geom(path, paint.stroke);
    AddRenderEntityWithFiltersToCurrentPass(entity, &geom, paint);
  }
}

void Canvas::DrawPaint(const Paint& paint) {
  Entity entity;
  entity.SetTransform(GetCurrentTransform());
  entity.SetBlendMode(paint.blend_mode);

  CoverGeometry geom;
  AddRenderEntityWithFiltersToCurrentPass(entity, &geom, paint);
}

// Optimization: if the texture has a color filter that is a simple
// porter-duff blend or matrix filter, then instead of performing a save layer
// we should swap out the shader for the porter duff blend shader and avoid a
// saveLayer. This optimization is important for Flame.
bool Canvas::AttemptColorFilterOptimization(
    const std::shared_ptr<Texture>& image,
    Rect source,
    Rect dest,
    const Paint& paint,
    const SamplerDescriptor& sampler,
    SourceRectConstraint src_rect_constraint) {
  if (!paint.color_filter ||                     //
      paint.image_filter != nullptr ||           //
      paint.invert_colors ||                     //
      paint.mask_blur_descriptor.has_value() ||  //
      !IsPipelineBlendOrMatrixFilter(paint.color_filter)) {
    return false;
  }

  if (paint.color_filter->type() == flutter::DlColorFilterType::kBlend) {
    const flutter::DlBlendColorFilter* blend_filter =
        paint.color_filter->asBlend();
    DrawImageRectAtlasGeometry geometry = DrawImageRectAtlasGeometry(
        /*texture=*/image,
        /*source=*/source,
        /*destination=*/dest,
        /*color=*/skia_conversions::ToColor(blend_filter->color()),
        /*blend_mode=*/blend_filter->mode(),
        /*desc=*/sampler,
        /*use_strict_src_rect=*/src_rect_constraint ==
            SourceRectConstraint::kStrict);

    auto atlas_contents = std::make_shared<AtlasContents>();
    atlas_contents->SetGeometry(&geometry);
    atlas_contents->SetAlpha(paint.color.alpha);

    Entity entity;
    entity.SetTransform(GetCurrentTransform());
    entity.SetBlendMode(paint.blend_mode);
    entity.SetContents(atlas_contents);

    AddRenderEntityToCurrentPass(entity);
  } else {
    // src_rect_constraint is only supported in the porter-duff mode
    // for now.
    if (src_rect_constraint == SourceRectConstraint::kStrict) {
      return false;
    }

    const flutter::DlMatrixColorFilter* matrix_filter =
        paint.color_filter->asMatrix();

    DrawImageRectAtlasGeometry geometry = DrawImageRectAtlasGeometry(
        /*texture=*/image,
        /*source=*/source,
        /*destination=*/dest,
        /*color=*/Color::Khaki(),            // ignored
        /*blend_mode=*/BlendMode::kSrcOver,  // ignored
        /*desc=*/sampler,
        /*use_strict_src_rect=*/src_rect_constraint ==
            SourceRectConstraint::kStrict);

    auto atlas_contents = std::make_shared<ColorFilterAtlasContents>();
    atlas_contents->SetGeometry(&geometry);
    atlas_contents->SetAlpha(paint.color.alpha);
    impeller::ColorMatrix color_matrix;
    matrix_filter->get_matrix(color_matrix.array);
    atlas_contents->SetMatrix(color_matrix);

    Entity entity;
    entity.SetTransform(GetCurrentTransform());
    entity.SetBlendMode(paint.blend_mode);
    entity.SetContents(atlas_contents);

    AddRenderEntityToCurrentPass(entity);
  }
  return true;
}

bool Canvas::AttemptDrawAntialiasedCircle(const Point& center,
                                          Scalar radius,
                                          const Paint& paint) {
  // The original source is retained in native4 replay. The opt-in continuous
  // wrapper exports its raw distance before combining shape and clip coverage.
  const bool compatible = !paint.HasColorFilter() && !paint.image_filter &&
                          !paint.invert_colors && !paint.color_source &&
                          !paint.mask_blur_descriptor.has_value();
  if (SelectLegacyAnalyticSourceRoute(
          renderer_.GetContext()->GetAvioAntialiasingConfig(),
          /*source_enabled=*/true, compatible, HasAvioDirect1xScopeProof()) ==
      LegacyAnalyticSourceRoute::kGeometry) {
    return false;
  }

  Entity entity;
  entity.SetTransform(GetCurrentTransform());
  entity.SetBlendMode(paint.blend_mode);

  const bool is_stroked = paint.style == Paint::Style::kStroke;
  std::unique_ptr<CircleGeometry> geom;
  if (is_stroked) {
    geom = std::make_unique<CircleGeometry>(center, radius, paint.stroke.width);
  } else {
    geom = std::make_unique<CircleGeometry>(center, radius);
  }
  geom->SetAntialiasPadding(kAntialiasPadding);

  auto contents =
      CircleContents::Make(std::move(geom), paint.color, is_stroked);
  if (!transform_stack_.back().raw_coverage &&
      paint.blend_mode == BlendMode::kSrcOver &&
      paint.coverage_mode == flutter::DlCoverageMode::kExternalLinearBackdrop) {
    entity.SetContents(
        std::make_shared<ExternalCoverageContents>(std::move(contents)));
  } else {
    entity.SetContents(std::move(contents));
  }
  AddRenderEntityToCurrentPass(entity);

  return true;
}

bool Canvas::IsShadowBlurDrawOperation(const Paint& paint) {
  // External coverage must be applied to the completed blurred mask.
  if (paint.coverage_mode == flutter::DlCoverageMode::kExternalLinearBackdrop) {
    return false;
  }
  if (paint.style != Paint::Style::kFill) {
    return false;
  }

  if (paint.color_source) {
    return false;
  }

  if (!paint.mask_blur_descriptor.has_value()) {
    return false;
  }

  // A blur sigma that is not positive enough should not result in a blur.
  // We test both the sigma value and the converted radius value as the
  // algorithms might use either and either indicates the blur is too small
  // to be noticeable.
  if (paint.mask_blur_descriptor->sigma.sigma <= kEhCloseEnough) {
    return false;
  }
  Radius radius = paint.mask_blur_descriptor->sigma;
  if (radius.radius <= kEhCloseEnough) {
    return false;
  }

  return true;
}

bool Canvas::AttemptDrawBlurredPathSource(const PathSource& source,
                                          const Paint& paint) {
  FML_DCHECK(IsShadowBlurDrawOperation);

  // This has_value() test should always succeed as it is checked by the
  // IsShadowBlurDrawOperation method which should have been called before
  // this method, but we check again here to avoid warnings from the
  // following code.
  if (paint.mask_blur_descriptor.has_value()) {
    // This value was determined by empirical eyesight tests so that the
    // shadow mesh results will match the results of the shape-specific
    // optimized shadow shaders.
    static constexpr Scalar kSigmaScale = 2.8f;

    Sigma sigma = paint.mask_blur_descriptor->sigma;
    const Matrix& matrix = GetCurrentTransform();
    Scalar basis_scale = matrix.GetMaxBasisLengthXY();
    Scalar device_radius = sigma.sigma * kSigmaScale * basis_scale;
    std::shared_ptr<ShadowVertices> shadow_vertices =
        ShadowPathGeometry::MakeAmbientShadowVertices(
            renderer_.GetTessellator(), source, device_radius, matrix);
    if (shadow_vertices) {
      PathBlurShape shape(source, std::move(shadow_vertices), sigma);
      return AttemptDrawBlur(shape, paint);
    }
  }
  return false;
}

Scalar Canvas::GetCommonRRectLikeRadius(const RoundingRadii& radii) {
  if (!radii.AreAllCornersSame()) {
    return -1;
  }
  const Size& corner_radii = radii.top_left;
  if (ScalarNearlyEqual(corner_radii.width, corner_radii.height)) {
    return corner_radii.width;
  }
  return -1;
}

bool Canvas::AttemptDrawBlurredRRect(const RoundRect& round_rect,
                                     const Paint& paint) {
  Scalar radius = GetCommonRRectLikeRadius(round_rect.GetRadii());
  if (radius < 0) {
    RoundRectPathSource source(round_rect);
    return AttemptDrawBlurredPathSource(source, paint);
  }
  RRectBlurShape shape(round_rect.GetBounds(), radius);
  return AttemptDrawBlur(shape, paint);
}

bool Canvas::AttemptDrawBlurredRSuperellipse(const RoundSuperellipse& rse,
                                             const Paint& paint) {
  Scalar radius = GetCommonRRectLikeRadius(rse.GetRadii());
  if (radius < 0) {
    RoundSuperellipsePathSource source(rse);
    return AttemptDrawBlurredPathSource(source, paint);
  }
  RSuperellipseBlurShape shape(rse.GetBounds(), radius);
  return AttemptDrawBlur(shape, paint);
}

bool Canvas::AttemptDrawBlur(BlurShape& shape, const Paint& paint) {
  FML_DCHECK(IsShadowBlurDrawOperation(paint));

  // For symmetrically mask blurred solid RRects, absorb the mask blur and use
  // a faster SDF approximation.
  Color rrect_color = paint.color;
  if (paint.invert_colors) {
    rrect_color = rrect_color.ApplyColorMatrix(kColorInversion);
  }
  if (paint.color_filter) {
    rrect_color = GetCPUColorFilterProc(paint.color_filter)(rrect_color);
  }

  Paint rrect_paint = {.mask_blur_descriptor = paint.mask_blur_descriptor};

  if (!rrect_paint.mask_blur_descriptor.has_value()) {
    // This should never happen in practice because the caller would have
    // first called |IsShadowBlurDrawOperation| on the paint object, but
    // we test anyway to make the compiler happy about the dereferences
    // below.
    return false;
  }

  // In some cases, we need to render the mask blur to a separate layer.
  //
  //   1. If the blur style is normal, we'll be drawing using one draw call and
  //      no clips. And so we can just wrap the RRect contents with the
  //      ImageFilter, which will get applied to the result as per usual.
  //
  //   2. If the blur style is solid, we combine the non-blurred RRect with the
  //      blurred RRect via two separate draw calls, and so we need to defer any
  //      fancy blending, translucency, or image filtering until after these two
  //      draws have been combined in a separate layer.
  //
  //   3. If the blur style is outer or inner, we apply the blur style via a
  //      clip. The ImageFilter needs to be applied to the mask blurred result.
  //      And so if there's an ImageFilter, we need to defer applying it until
  //      after the clipped RRect blur has been drawn to a separate texture.
  //      However, since there's only one draw call that produces color, we
  //      don't need to worry about the blend mode or translucency (unlike with
  //      BlurStyle::kSolid).
  //
  if ((paint.mask_blur_descriptor->style !=
           FilterContents::BlurStyle::kNormal &&
       paint.image_filter) ||
      (paint.mask_blur_descriptor->style == FilterContents::BlurStyle::kSolid &&
       (!rrect_color.IsOpaque() || paint.blend_mode != BlendMode::kSrcOver))) {
    Rect render_bounds = shape.GetBounds();
    if (paint.mask_blur_descriptor->style !=
        FilterContents::BlurStyle::kInner) {
      render_bounds =
          render_bounds.Expand(paint.mask_blur_descriptor->sigma.sigma * 4.0);
    }
    // Defer the alpha, blend mode, and image filter to a separate layer.
    SaveLayer(
        Paint{
            .color = Color::White().WithAlpha(rrect_color.alpha),
            .image_filter = paint.image_filter,
            .blend_mode = paint.blend_mode,
        },
        render_bounds, nullptr, ContentBoundsPromise::kContainsContents, 1u);
    rrect_paint.color = rrect_color.WithAlpha(1);
  } else {
    rrect_paint.color = rrect_color;
    rrect_paint.blend_mode = paint.blend_mode;
    rrect_paint.image_filter = paint.image_filter;
    Save(1u);
  }

  auto draw_blurred_rrect = [this, &rrect_paint, &shape]() {
    std::shared_ptr<SolidBlurContents> contents =
        shape.BuildBlurContent(rrect_paint.mask_blur_descriptor->sigma);
    FML_DCHECK(contents);

    contents->SetColor(rrect_paint.color);

    Entity blurred_rrect_entity;
    blurred_rrect_entity.SetTransform(GetCurrentTransform());
    blurred_rrect_entity.SetBlendMode(rrect_paint.blend_mode);

    rrect_paint.mask_blur_descriptor = std::nullopt;
    blurred_rrect_entity.SetContents(
        rrect_paint.WithFilters(renderer_, std::move(contents)));
    AddRenderEntityToCurrentPass(blurred_rrect_entity);
  };

  switch (rrect_paint.mask_blur_descriptor->style) {
    case FilterContents::BlurStyle::kNormal: {
      draw_blurred_rrect();
      break;
    }
    case FilterContents::BlurStyle::kSolid: {
      // First, draw the blurred RRect.
      draw_blurred_rrect();
      // Then, draw the non-blurred RRect on top.
      Entity entity;
      entity.SetTransform(GetCurrentTransform());
      entity.SetBlendMode(rrect_paint.blend_mode);

      const Geometry& geom = shape.BuildDrawGeometry();
      AddRenderEntityWithFiltersToCurrentPass(entity, &geom, rrect_paint,
                                              /*reuse_depth=*/true);
      break;
    }
    case FilterContents::BlurStyle::kOuter: {
      const Geometry& geom = shape.BuildDrawGeometry();
      ClipGeometry(geom, Entity::ClipOperation::kDifference);
      draw_blurred_rrect();
      break;
    }
    case FilterContents::BlurStyle::kInner: {
      const Geometry& geom = shape.BuildDrawGeometry();
      ClipGeometry(geom, Entity::ClipOperation::kIntersect);
      draw_blurred_rrect();
      break;
    }
  }

  Restore();

  return true;
}

bool Canvas::AttemptDrawLineSDF(const Point& p0,
                                const Point& p1,
                                const Paint& paint,
                                bool reuse_depth) {
  if (!UseLegacySdfSource(paint)) {
    return false;
  }
  // Draw the line as a filled rectangle with width=line_length and
  // height=stroke_width.

  Paint rect_paint = paint;
  rect_paint.style = Paint::Style::kFill;

  Scalar line_length = p0.GetDistance(p1);
  if (line_length == 0.0f && paint.stroke.cap == Cap::kButt) {
    // 0 length line with butt caps is invisible.
    return true;
  }
  Scalar half_stroke_width = paint.stroke.width * 0.5f;
  Scalar half_length = line_length * 0.5f;

  // For Butt stroke caps, the rect width is line_length. For Square and Round
  // stroke caps, the rect extends past the line's endpoints by
  // half_stroke_width at each end.
  if (paint.stroke.cap != Cap::kButt) {
    half_length += half_stroke_width;
  }

  // The axis-aligned origin-centered rect which the line will be drawn as.
  Rect rect = Rect::MakeEllipseBounds(Point(0.0f, 0.0f),
                                      Point(half_length, half_stroke_width));

  // A transform matrix is used to rotate and translate the rect to match the
  // position of the input line.

  // Unit vector along the line. Fallback to (1, 0) if length is 0.
  Vector2 u =
      line_length > 0.0f ? ((p1 - p0) / line_length) : Point(1.0f, 0.0f);
  Vector2 perp = u.PerpendicularRight();
  Point center = (p0 + p1) * 0.5f;
  Matrix rect_to_line_transform = Matrix::MakeColumn(
      // X basis: unit vector along the line
      u.x, u.y, 0.0f, 0.0f,
      // Y basis: unit vector perpendicular to the line
      perp.x, perp.y, 0.0f, 0.0f,
      // Z basis: unchanged
      0.0f, 0.0f, 1.0f, 0.0f,
      // Translation: to line center
      center.x, center.y, 0.0f, 1.0f);

  // Expand rect to 1 pixel minimum dimensions if applicable.
  if (!GetCurrentTransform().HasPerspective2D()) {
    auto [expanded, alpha_scaled_color] = ExpandRectToPixelMinimum(
        rect, paint.color, GetCurrentTransform() * rect_to_line_transform,
        // Don't scale alpha when stroke width is 0. This draws a hairline that
        // is always 1 pixel regardless of the transform.
        /*scale_alpha=*/paint.stroke.width != 0.0f);

    if (expanded.IsEmpty()) {
      // Line is invisible due to transform scaling or alpha scaling.
      return true;
    }

    rect_paint.color = alpha_scaled_color;
    rect = expanded;
  }

  UberSDFParameters params;
  if (paint.stroke.cap == Cap::kRound) {
    params = UberSDFParameters::MakeRoundedRect(
        /*color=*/rect_paint.color,
        /*rect=*/rect,
        /*radii=*/
        RoundingRadii::MakeRadius(rect.GetHeight() * 0.5f),
        /*stroke=*/std::nullopt);
  } else {
    params = UberSDFParameters::MakeRect(
        /*color=*/rect_paint.color,
        /*rect=*/rect,
        /*stroke=*/std::nullopt);
  }
  AddRenderSDFEntityToCurrentPass(paint, params, reuse_depth,
                                  /*shape_transform=*/rect_to_line_transform);
  return true;
}

void Canvas::DrawLine(const Point& p0,
                      const Point& p1,
                      const Paint& paint,
                      bool reuse_depth) {
  if (AttemptDrawLineSDF(p0, p1, paint, reuse_depth)) {
    return;
  }

  Entity entity;
  entity.SetTransform(GetCurrentTransform());
  entity.SetBlendMode(paint.blend_mode);

  auto geometry = std::make_unique<LineGeometry>(p0, p1, paint.stroke);

  AddRenderEntityWithFiltersToCurrentPass(entity, geometry.get(), paint,
                                          reuse_depth);
}

void Canvas::DrawDashedLine(const Point& p0,
                            const Point& p1,
                            Scalar on_length,
                            Scalar off_length,
                            const Paint& paint) {
  // Reasons to defer to regular DrawLine:
  // - performance for degenerate and "regular line" cases
  // - length is non-positive - DrawLine will draw appropriate "dot"
  // - off_length is non-positive - no gaps, DrawLine will draw it solid
  // - on_length is negative - invalid dashing
  //
  // Note that a 0 length "on" dash will draw "dot"s every "off" distance
  // apart so we proceed with the dashing process in that case.
  Scalar length = p0.GetDistance(p1);
  if (length > 0.0f && on_length >= 0.0f && off_length > 0.0f) {
    Entity entity;
    entity.SetTransform(GetCurrentTransform());
    entity.SetBlendMode(paint.blend_mode);

    StrokeDashedLineGeometry geom(p0, p1, on_length, off_length, paint.stroke);
    AddRenderEntityWithFiltersToCurrentPass(entity, &geom, paint);
  } else {
    DrawLine(p0, p1, paint);
  }
}

void Canvas::DrawRect(const Rect& rect, const Paint& paint) {
  if (paint.style == Paint::Style::kFill && rect.IsEmpty()) {
    return;
  }

  if (IsShadowBlurDrawOperation(paint)) {
    RRectBlurShape shape(rect, 0.0f);
    if (AttemptDrawBlur(shape, paint)) {
      return;
    }
  }

  if (UseLegacySdfSource(paint)) {
    Rect effective_rect = rect;
    Color effective_color = paint.color;

    // Expand rect to 1 pixel minimum dimensions if applicable.
    if (paint.style == Paint::Style::kFill &&
        !GetCurrentTransform().HasPerspective2D()) {
      auto [expanded, alpha_scaled_color] = ExpandRectToPixelMinimum(
          rect, paint.color, GetCurrentTransform(), /*scale_alpha=*/true);

      if (expanded.IsEmpty()) {
        // Rect is invisible due to transform scaling or alpha scaling.
        return;
      }

      effective_rect = expanded;
      effective_color = alpha_scaled_color;
    }

    auto params = UberSDFParameters::MakeRect(
        /*color=*/effective_color,
        /*rect=*/effective_rect,
        /*stroke=*/paint.GetStroke());
    AddRenderSDFEntityToCurrentPass(paint, params);
    return;
  }

  Entity entity;
  entity.SetTransform(GetCurrentTransform());
  entity.SetBlendMode(paint.blend_mode);

  if (paint.style == Paint::Style::kStroke) {
    StrokeRectGeometry geom(rect, paint.stroke);
    AddRenderEntityWithFiltersToCurrentPass(entity, &geom, paint);
  } else {
    FillRectGeometry geom(rect);
    AddRenderEntityWithFiltersToCurrentPass(entity, &geom, paint);
  }
}

void Canvas::DrawOval(const Rect& rect, const Paint& paint) {
  // TODO(jonahwilliams): This additional condition avoids an assert in the
  // stroke circle geometry generator. I need to verify the condition that this
  // assert prevents.
  if (rect.IsSquare() && (paint.style == Paint::Style::kFill ||
                          (paint.style == Paint::Style::kStroke &&
                           paint.stroke.width < rect.GetWidth()))) {
    // Circles have slightly less overhead and can do stroking
    DrawCircle(rect.GetCenter(), rect.GetWidth() * 0.5f, paint);
    return;
  }

  if (IsShadowBlurDrawOperation(paint)) {
    if (rect.IsSquare()) {
      // RRectBlurShape takes the corner radii which are half of the
      // overall width and height of the DrawOval bounds rect.
      RRectBlurShape shape(rect, rect.GetWidth() * 0.5f);
      if (AttemptDrawBlur(shape, paint)) {
        return;
      }
    } else {
      EllipsePathSource source(rect);
      if (AttemptDrawBlurredPathSource(source, paint)) {
        return;
      }
    }
  }

  Entity entity;
  entity.SetTransform(GetCurrentTransform());
  entity.SetBlendMode(paint.blend_mode);

  if (UseLegacySdfSource(paint)) {
    UberSDFParameters params;

    if (paint.style == Paint::Style::kStroke) {
      params = UberSDFParameters::MakeOval(paint.color, rect, paint.stroke);
    } else {
      params = UberSDFParameters::MakeOval(paint.color, rect, std::nullopt);
    }

    AddRenderSDFEntityToCurrentPass(paint, params);
    return;
  }

  if (paint.style == Paint::Style::kStroke) {
    StrokeEllipseGeometry geom(rect, paint.stroke);
    AddRenderEntityWithFiltersToCurrentPass(entity, &geom, paint);
  } else {
    EllipseGeometry geom(rect);
    AddRenderEntityWithFiltersToCurrentPass(entity, &geom, paint);
  }
}

void Canvas::DrawArc(const Arc& arc, const Paint& paint) {
  if (arc.GetOvalBounds().IsEmpty() || arc.GetSweep().degrees == 0) {
    return;
  }
  if (renderer_.GetContext()->GetAvioAntialiasingConfig().RequestsContinuous(
          AvioContinuousClass::kArc) &&
      paint.anti_alias && !paint.mask_blur_descriptor) {
    AddRenderSDFEntityToCurrentPass(
        paint, UberSDFParameters::MakeArc(paint.color, arc, paint.GetStroke()));
    return;
  }
  Entity entity;
  entity.SetTransform(GetCurrentTransform());
  entity.SetBlendMode(paint.blend_mode);

  if (paint.style == Paint::Style::kFill) {
    ArcGeometry geom(arc);
    AddRenderEntityWithFiltersToCurrentPass(entity, &geom, paint);
    return;
  }

  const Rect& oval_bounds = arc.GetOvalBounds();
  if (paint.stroke.width > oval_bounds.GetSize().MaxDimension()) {
    // This is a special case for rendering arcs whose stroke width is so large
    // you are effectively drawing a sector of a circle.
    // https://github.com/flutter/flutter/issues/158567
    Arc expanded_arc(oval_bounds.Expand(Size(paint.stroke.width * 0.5f)),
                     arc.GetStart(), arc.GetSweep(), true);

    ArcGeometry geom(expanded_arc);
    AddRenderEntityWithFiltersToCurrentPass(entity, &geom, paint);
    return;
  }

  // IncludeCenter incurs lots of extra work for stroking an arc, including:
  // - It introduces segments to/from the center point (not too hard).
  // - It introduces joins on those segments (a bit more complicated).
  // - Even if the sweep is >=360 degrees, we still draw the segment to
  //   the center and it basically looks like a pie cut into the complete
  //   boundary circle, as if the slice were cut, but not extracted
  //   (hard to express as a continuous kTriangleStrip).
  if (!arc.IncludeCenter()) {
    if (arc.IsFullCircle()) {
      return DrawOval(oval_bounds, paint);
    }

    // Our fast stroking code only works for circular bounds as it assumes
    // that the inner and outer radii can be scaled along each angular step
    // of the arc - which is not true for elliptical arcs where the inner
    // and outer samples are perpendicular to the traveling direction of the
    // elliptical curve which may not line up with the center of the bounds.
    if (oval_bounds.IsSquare()) {
      ArcGeometry geom(arc, paint.stroke);
      AddRenderEntityWithFiltersToCurrentPass(entity, &geom, paint);
      return;
    }
  }

  ArcStrokeGeometry geom(arc, paint.stroke);
  AddRenderEntityWithFiltersToCurrentPass(entity, &geom, paint);
}

void Canvas::DrawRoundRect(const RoundRect& round_rect, const Paint& paint) {
  if (paint.style == Paint::Style::kFill && round_rect.IsEmpty()) {
    return;
  }

  if (IsShadowBlurDrawOperation(paint)) {
    if (AttemptDrawBlurredRRect(round_rect, paint)) {
      return;
    }
  }

  const RoundingRadii& radii = round_rect.GetRadii();

  if (UseLegacySdfSource(paint) && radii.AreAllCornersCircular()) {
    Color effective_color = paint.color;
    Rect bounds = round_rect.GetBounds();

    // Expand rrect bounds to 1 pixel minimum dimensions if applicable.
    if (paint.style == Paint::Style::kFill &&
        !GetCurrentTransform().HasPerspective2D()) {
      auto [expanded, alpha_scaled_color] = ExpandRectToPixelMinimum(
          bounds, paint.color, GetCurrentTransform(), /*scale_alpha=*/true);

      if (expanded.IsEmpty()) {
        // RRect is invisible due to transform scaling or alpha scaling.
        return;
      }

      bounds = expanded;
      effective_color = alpha_scaled_color;
    }

    auto params = UberSDFParameters::MakeRoundedRect(
        /*color=*/effective_color,
        /*rect=*/bounds,
        /*radii=*/radii,
        /*stroke=*/paint.style == Paint::Style::kStroke
            ? std::make_optional(paint.stroke)
            : std::nullopt);
    AddRenderSDFEntityToCurrentPass(paint, params);
    return;
  }

  if (round_rect.GetRadii().AreAllCornersSame() &&
      paint.style == Paint::Style::kFill) {
    Entity entity;
    entity.SetTransform(GetCurrentTransform());
    entity.SetBlendMode(paint.blend_mode);

    RoundRectGeometry geom(round_rect.GetBounds(),
                           round_rect.GetRadii().top_left);
    AddRenderEntityWithFiltersToCurrentPass(entity, &geom, paint);
    return;
  }

  Entity entity;
  entity.SetTransform(GetCurrentTransform());
  entity.SetBlendMode(paint.blend_mode);

  if (paint.style == Paint::Style::kFill) {
    FillRoundRectGeometry geom(round_rect);
    AddRenderEntityWithFiltersToCurrentPass(entity, &geom, paint);
  } else {
    StrokeRoundRectGeometry geom(round_rect, paint.stroke);
    AddRenderEntityWithFiltersToCurrentPass(entity, &geom, paint);
  }
}

void Canvas::DrawDiffRoundRect(const RoundRect& outer,
                               const RoundRect& inner,
                               const Paint& paint) {
  if (outer.IsEmpty()) {
    return;
  }
  if (renderer_.GetContext()->GetAvioAntialiasingConfig().RequestsContinuous(
          AvioContinuousClass::kBorderedRoundedRect) &&
      paint.anti_alias && !paint.mask_blur_descriptor) {
    auto params =
        UberSDFParameters::MakeBorderedRoundedRect(paint.color, outer, inner);
    params.stroke = paint.GetStroke();
    AddRenderSDFEntityToCurrentPass(paint, params);
    return;
  }
  Entity entity;
  entity.SetTransform(GetCurrentTransform());
  entity.SetBlendMode(paint.blend_mode);

  if (paint.style == Paint::Style::kFill) {
    FillDiffRoundRectGeometry geom(outer, inner);
    AddRenderEntityWithFiltersToCurrentPass(entity, &geom, paint);
  } else {
    StrokeDiffRoundRectGeometry geom(outer, inner, paint.stroke);
    AddRenderEntityWithFiltersToCurrentPass(entity, &geom, paint);
  }
}

void Canvas::DrawRoundSuperellipse(const RoundSuperellipse& round_superellipse,
                                   const Paint& paint) {
  if (IsShadowBlurDrawOperation(paint)) {
    if (AttemptDrawBlurredRSuperellipse(round_superellipse, paint)) {
      return;
    }
  }

  Entity entity;
  entity.SetTransform(GetCurrentTransform());
  entity.SetBlendMode(paint.blend_mode);

  if (UseLegacySdfSource(paint)) {
    auto round_superellipse_params = RoundSuperellipseParam::MakeBoundsRadii(
        round_superellipse.GetBounds(), round_superellipse.GetRadii());

    if (round_superellipse_params.all_corners_same) {
      auto params = UberSDFParameters::MakeRoundedSuperellipse(
          /*color=*/paint.color,
          /*bounds=*/round_superellipse.GetBounds(),
          /*round_superellipse_params=*/round_superellipse_params,
          /*stroke=*/paint.GetStroke());

      AddRenderSDFEntityToCurrentPass(paint, params);
      return;
    } else {
      auto contents = ComplexRoundedSuperellipseContents::Make(
          /*color=*/paint.color_source ? Color::White() : paint.color,
          /*bounds=*/round_superellipse.GetBounds(),
          /*round_superellipse_params=*/round_superellipse_params,
          /*stroke=*/paint.GetStroke());

      const Geometry* geom = contents->GetGeometry();

      if (paint.color_source) {
        std::shared_ptr<Contents> color_source_contents =
            paint.CreateContents(renderer_, geom);
        std::shared_ptr<Contents> final_contents =
            ColorFilterContents::MakeBlend(
                BlendMode::kSrcIn, {FilterInput::Make(std::move(contents)),
                                    FilterInput::Make(color_source_contents)});

        Paint new_paint = paint;
        new_paint.color_source = nullptr;
        AddRenderEntityWithFiltersToCurrentPass(entity, geom, new_paint,
                                                /*reuse_depth=*/false,
                                                /*override_contents=*/
                                                std::move(final_contents));
      } else {
        AddRenderEntityWithFiltersToCurrentPass(entity, geom, paint,
                                                /*reuse_depth=*/false,
                                                /*override_contents=*/
                                                std::move(contents));
      }
      return;
    }
  }

  if (paint.style == Paint::Style::kFill) {
    RoundSuperellipseGeometry geom(round_superellipse.GetBounds(),
                                   round_superellipse.GetRadii());
    AddRenderEntityWithFiltersToCurrentPass(entity, &geom, paint);
  } else {
    StrokeRoundSuperellipseGeometry geom(round_superellipse, paint.stroke);
    AddRenderEntityWithFiltersToCurrentPass(entity, &geom, paint);
  }
}

void Canvas::DrawCircle(const Point& center,
                        Scalar radius,
                        const Paint& paint) {
  if (IsShadowBlurDrawOperation(paint)) {
    Rect bounds = Rect::MakeCircleBounds(center, radius);
    RRectBlurShape shape(bounds, radius);
    if (AttemptDrawBlur(shape, paint)) {
      return;
    }
  }

  if (UseLegacySdfSource(paint)) {
    auto params = UberSDFParameters::MakeCircle(
        /*color=*/paint.color, /*center=*/center, /*radius=*/radius,
        /*stroke=*/paint.GetStroke());
    AddRenderSDFEntityToCurrentPass(paint, params);
    return;
  }

  if (AttemptDrawAntialiasedCircle(center, radius, paint)) {
    return;
  }

  Entity entity;
  entity.SetTransform(GetCurrentTransform());
  entity.SetBlendMode(paint.blend_mode);

  if (paint.style == Paint::Style::kStroke) {
    CircleGeometry geom(center, radius, paint.stroke.width);
    AddRenderEntityWithFiltersToCurrentPass(entity, &geom, paint);
  } else {
    CircleGeometry geom(center, radius);
    AddRenderEntityWithFiltersToCurrentPass(entity, &geom, paint);
  }
}

void Canvas::ClipGeometry(const Geometry& geometry,
                          Entity::ClipOperation clip_op,
                          bool is_aa,
                          std::optional<AvioContinuousClip> continuous) {
  if (IsSkipping()) {
    return;
  }

  // Ideally the clip depth would be greater than the current rendering
  // depth because any rendering calls that follow this clip operation will
  // pre-increment the depth and then be rendering above our clip depth,
  // but that case will be caught by the CHECK in AddRenderEntity above.
  // In practice we sometimes have a clip set with no rendering after it
  // and in such cases the current depth will equal the clip depth.
  // Eventually the DisplayList should optimize these out, but it is hard
  // to know if a clip will actually be used in advance of storing it in
  // the DisplayList buffer.
  // See https://github.com/flutter/flutter/issues/147021
  FML_DCHECK(current_depth_ <= transform_stack_.back().clip_depth)
      << current_depth_ << " <=? " << transform_stack_.back().clip_depth;
  uint32_t clip_depth = transform_stack_.back().clip_depth;

  const Matrix clip_transform =
      Matrix::MakeTranslation(Vector3(-GetGlobalPassPosition())) *
      GetCurrentTransform();

  std::optional<Rect> clip_coverage = geometry.GetCoverage(clip_transform);
  if (!clip_coverage.has_value()) {
    return;
  }
  if (clip_op == Entity::ClipOperation::kDifference &&
      clip_coverage->IsEmpty()) {
    return;
  }

  // A frozen declaration token and the whole physical clip stack authorize a
  // correlated specialized route. A missing identity retains native replay.
  bool classified_scissor = false;
  std::optional<CoverageClipDecision> clip_decision;
  if (coverage_display_list_plan_) {
    std::array<uint64_t, AvioSample4ClipDescriptor::kMaxDepth> parent_tokens{};
    size_t parent_count = 0;
    const auto& parent = transform_stack_.back().sample4_clip;
    if (transform_stack_.back().sample4_clip_complete && parent) {
      if (!parent->ForEachNode([&](const auto& entry) {
            if (parent_count == parent_tokens.size()) {
              return false;
            }
            parent_tokens[parent_count++] = entry.declaration_token;
            return true;
          })) {
        parent_count = 0;
      }
    }
    const Rect physical = clip_coverage->Shift(GetGlobalPassPosition());
    clip_decision = coverage_display_list_plan_->FindClipDecision(
        physical, GetCurrentTransform(), clip_op, geometry.IsAxisAlignedRect(),
        is_aa, std::span(parent_tokens).first(parent_count));
    classified_scissor =
        geometry.IsAxisAlignedRect() && clip_decision &&
        clip_decision->GetStrategy() == ClipCoverageStrategy::kScissorOnly &&
        GetCurrentTransform().IsAligned2D() &&
        CanUseRectClipScissor4(physical, clip_op);
  }

  if (!continuous && geometry.IsAxisAlignedRect()) {
    if (const auto bounds = geometry.GetCoverage(Matrix{})) {
      continuous = AvioContinuousClip::RectClip(*bounds);
    }
  }
  const auto& aa_config = renderer_.GetContext()->GetAvioAntialiasingConfig();
  const bool analytic_clip =
      is_aa && continuous &&
      aa_config.RequestsContinuous(continuous->shape_class);
  std::shared_ptr<const AvioContinuousClipExpression> next_expression;
  if (analytic_clip) {
    auto primitive = continuous->Transform(clip_transform);
    auto expression = renderer_.AcquireAvioContinuousClipExpression(
        transform_stack_.back().continuous_clip);
    if (!primitive || !expression ||
        !expression->Append(*primitive,
                            clip_op == Entity::ClipOperation::kDifference)) {
      VALIDATION_LOG << "Continuous clip state admission failed.";
      rendering_failed_ = true;
      return;
    }
    next_expression = std::move(expression);
    transform_stack_.back().continuous_clip = next_expression;
    // Scissor is only a conservative bound. Retain the analytic fringe and
    // final distance expression instead of clipping at the unexpanded edge.
    if (!clip_coverage->IsEmpty()) {
      clip_coverage = clip_coverage->Expand(1.f);
    }
  }
  ClipContents clip_contents(
      clip_coverage.value(),
      /*is_axis_aligned_rect=*/!analytic_clip && geometry.IsAxisAlignedRect() &&
          (classified_scissor ||
           GetCurrentTransform().IsTranslationScaleOnly()));
  clip_contents.SetClipOperation(clip_op);
  if (next_expression) {
    transform_stack_.back().sample4_clip.reset();
    transform_stack_.back().sample4_clip_complete = false;
    clip_contents.SetContinuousClip(next_expression);
  }

  EntityPassClipStack::ClipStateResult clip_state_result =
      clip_coverage_stack_.RecordClip(
          clip_contents,                                     //
          /*transform=*/clip_transform,                      //
          /*global_pass_position=*/GetGlobalPassPosition(),  //
          /*clip_depth=*/clip_depth,                         //
          /*clip_height_floor=*/GetClipHeightFloor(),        //
          /*is_aa=*/is_aa);

  ++transform_stack_.back().clip_height;
  ++transform_stack_.back().num_clips;
  if (!clip_state_result.clip_did_change && !clip_state_result.should_render &&
      !renderer_.UsesAvioCoverage()) {
    return;
  }
  auto clip_pass = GetCurrentRenderPass();
  if (!clip_pass) {
    return;
  }
  if (clip_state_result.clip_did_change) {
    // We only need to update the pass scissor if the clip state has changed.
    SetClipScissor(clip_coverage_stack_.CurrentClipCoverage(), *clip_pass,
                   GetGlobalPassPosition());
  }

  if (!clip_state_result.should_render) {
    if (renderer_.UsesAvioCoverage()) {
      // Preserve an exact declaration token even when native clipping needed
      // only the rounded/intersected scissor. The flattened recipe must carry
      // this restriction through a deeper saved stack.
      const auto coverage = clip_coverage_stack_.CurrentClipCoverage();
      if (coverage) {
        if (auto quad = CoverageConvexQuad4::Make(
                coverage->Shift(-GetGlobalPassPosition()).GetPoints())) {
          RetainSample4Clip({.quad = *quad,
                             .clip_depth = clip_depth,
                             .operation = ClipOperation::kIntersect},
                            clip_decision ? &*clip_decision : nullptr,
                            *clip_pass);
        }
      }
    }
    return;
  }

  // Note: this is a bit of a hack. Its not possible to construct a geometry
  // result without begninning the render pass. We should refactor the geometry
  // objects so that they only need a reference to the render pass size and/or
  // orthographic transform.
  Entity entity;
  entity.SetTransform(clip_transform);
  entity.SetClipDepth(clip_depth);

  if (next_expression) {
    if (!clip_contents.Render(renderer_, *clip_pass, clip_depth)) {
      rendering_failed_ = true;
    }
    return;
  }
  if (renderer_.UsesAvioCoverage() && is_aa) {
    if (renderer_.GetCoveragePathAtlas() && geometry.IsAxisAlignedRect() &&
        clip_transform.IsAffine()) {
      const auto rectangle = geometry.GetCoverage(Matrix{});
      if (rectangle) {
        auto points = rectangle->GetPoints();
        for (auto& point : points) {
          point = clip_transform * point;
        }
        if (auto quad = CoverageConvexQuad4::Make(points)) {
          RetainSample4Clip(
              {.quad = *quad, .clip_depth = clip_depth, .operation = clip_op},
              clip_decision ? &*clip_decision : nullptr, *clip_pass);
          clip_contents.SetCoverageQuad(*quad);
          clip_coverage_stack_.GetLastReplayResult()
              .clip_contents.SetCoverageQuad(*quad);
          if (!clip_contents.Render(renderer_, *clip_pass, clip_depth)) {
            rendering_failed_ = true;
          }
          return;
        }
      }
    }
    renderer_.ReclaimUnusedAvioSample4Clips();
    const auto acquired = CoverageMaskContents::TryAcquireClipPathMask(
        renderer_, clip_transform, clip_pass->GetRenderTargetSize(), geometry);
    if (acquired.status == PreparedFillMaskStatus::kFailed) {
      rendering_failed_ = true;
      return;
    }
    if (acquired.status == PreparedFillMaskStatus::kPrepared ||
        acquired.status == PreparedFillMaskStatus::kEmpty) {
      std::vector<CoverageMaskTile> masks;
      if (acquired.mask) {
        masks.push_back(*acquired.mask);
        AvioSample4ClipNode node = {.mask = *acquired.mask,
                                    .clip_depth = clip_depth,
                                    .operation = clip_op};
        PopulateSample4CoverageProof(
            node, clip_transform, continuous,
            {.geometry = &geometry,
             .covers_area = [](const void* value, const Matrix& transform,
                               IRect box) {
               return static_cast<const Geometry*>(value)->CoversArea(transform,
                                                                      box);
             }});
        RetainSample4Clip(std::move(node),
                          clip_decision ? &*clip_decision : nullptr,
                          *clip_pass);
      } else {
        transform_stack_.back().sample4_clip.reset();
        transform_stack_.back().sample4_clip_complete = false;
        clip_pass->SetAvioSample4Clip(nullptr, false);
      }
      clip_contents.SetCoverageMasks(masks);
      clip_coverage_stack_.GetLastReplayResult().clip_contents.SetCoverageMasks(
          std::move(masks));
      if (!clip_contents.Render(renderer_, *clip_pass, clip_depth)) {
        rendering_failed_ = true;
      }
      return;
    }
  }

  GeometryResult geometry_result = geometry.GetPositionBuffer(renderer_,  //
                                                              entity,     //
                                                              *clip_pass  //
  );
  if (renderer_.UsesAvioCoverage() && geometry_result.vertex_buffer) {
    AvioSample4ClipNode node = {.geometry = geometry_result,
                                .physical_bounds = *clip_coverage,
                                .clip_depth = clip_depth,
                                .operation = clip_op};
    PopulateSample4CoverageProof(
        node, clip_transform, continuous,
        {.geometry = &geometry,
         .covers_area = [](const void* value, const Matrix& transform,
                           IRect box) {
           return static_cast<const Geometry*>(value)->CoversArea(transform,
                                                                  box);
         }});
    RetainSample4Clip(std::move(node),
                      clip_decision ? &*clip_decision : nullptr, *clip_pass);
  } else {
    transform_stack_.back().sample4_clip.reset();
    transform_stack_.back().sample4_clip_complete = false;
    clip_pass->SetAvioSample4Clip(nullptr, false);
  }
  clip_contents.SetGeometry(geometry_result);
  clip_coverage_stack_.GetLastReplayResult().clip_contents.SetGeometry(
      geometry_result);

  if (!clip_contents.Render(renderer_, *clip_pass, clip_depth)) {
    rendering_failed_ = true;
  }
}

void Canvas::DrawPoints(const Point points[],
                        uint32_t count,
                        Scalar radius,
                        const Paint& paint,
                        PointStyle point_style) {
  if (radius <= 0) {
    return;
  }

  Entity entity;
  entity.SetTransform(GetCurrentTransform());
  entity.SetBlendMode(paint.blend_mode);

  PointFieldGeometry geom(points, count, radius,
                          /*round=*/point_style == PointStyle::kRound);
  AddRenderEntityWithFiltersToCurrentPass(entity, &geom, paint);
}

void Canvas::DrawImage(const std::shared_ptr<Texture>& image,
                       Point offset,
                       const Paint& paint,
                       const SamplerDescriptor& sampler) {
  if (!image) {
    return;
  }

  const Rect source = Rect::MakeSize(image->GetSize());
  const Rect dest = source.Shift(offset);

  DrawImageRect(image, source, dest, paint, sampler);
}

void Canvas::DrawImageRect(const std::shared_ptr<Texture>& image,
                           Rect source,
                           Rect dest,
                           const Paint& paint,
                           const SamplerDescriptor& sampler,
                           SourceRectConstraint src_rect_constraint) {
  if (!image || source.IsEmpty() || dest.IsEmpty()) {
    return;
  }

  ISize size = image->GetSize();
  if (size.IsEmpty()) {
    return;
  }

  std::optional<Rect> clipped_source =
      source.Intersection(Rect::MakeSize(size));
  if (!clipped_source) {
    return;
  }

  const bool continuous_image_edge =
      paint.anti_alias &&
      renderer_.GetContext()->GetAvioAntialiasingConfig().RequestsContinuous(
          AvioContinuousClass::kImageEdge);
  const auto image_decision =
      coverage_display_list_plan_
          ? coverage_display_list_plan_->FindImageDecision(
                dest, GetCurrentTransform(), paint.anti_alias, paint.blend_mode)
          : std::nullopt;
  const bool direct_image =
      image_decision &&
      image_decision->route ==
          CoverageImageDecision::Route::kDirectWithoutCoverage &&
      image_decision->fully_joint_mask && !continuous_image_edge &&
      !transform_stack_.back().continuous_clip;
  const bool analytic_image_1x =
      image_decision &&
      image_decision->route ==
          CoverageImageDecision::Route::kAnalyticJointMask1x &&
      image_decision->fully_joint_mask &&
      image_decision->no_external_fringe_correlation &&
      HasAvioDirect1xScopeProof() && !continuous_image_edge &&
      !transform_stack_.back().sample4_clip;
  if (analytic_image_1x && *clipped_source != source) {
    // The frozen source-bound proof must agree with actual texture cropping.
    // A changed destination could introduce an unclassified correlated edge.
    rendering_failed_ = true;
    return;
  }
  if (!continuous_image_edge &&
      AttemptColorFilterOptimization(image, source, dest, paint, sampler,
                                     src_rect_constraint)) {
    return;
  }

  if (*clipped_source != source) {
    Scalar sx = dest.GetWidth() / source.GetWidth();
    Scalar sy = dest.GetHeight() / source.GetHeight();
    Scalar tx = dest.GetLeft() - source.GetLeft() * sx;
    Scalar ty = dest.GetTop() - source.GetTop() * sy;
    Matrix src_to_dest = Matrix::MakeTranslateScale({sx, sy, 1}, {tx, ty, 0});
    dest = clipped_source->TransformBounds(src_to_dest);
  }

  auto texture_contents = TextureContents::MakeRect(dest);
  texture_contents->SetTexture(image);
  texture_contents->SetContinuousImageEdge(continuous_image_edge);
  texture_contents->SetSample4ImageCoverage(!direct_image);
  texture_contents->SetAnalyticSample4Image1x(analytic_image_1x);
  const bool defer_geometry =
      continuous_image_edge && !paint.image_filter &&
      !paint.mask_blur_descriptor &&
      (paint.HasColorFilter() ||
       paint.blend_mode > Entity::kLastPipelineBlendMode);
  texture_contents->SetDeferGeometryCoverage(defer_geometry);
  std::optional<AvioContinuousClip> own_geometry;
  if (defer_geometry) {
    own_geometry = AvioContinuousClip::RectClip(dest);
    own_geometry->shape_class = AvioContinuousClass::kImageEdge;
  }
  texture_contents->SetSourceRect(*clipped_source);
  texture_contents->SetStrictSourceRect(src_rect_constraint ==
                                        SourceRectConstraint::kStrict);
  texture_contents->SetSamplerDescriptor(sampler);
  texture_contents->SetOpacity(paint.color.alpha);
  texture_contents->SetCoverageMode(
      transform_stack_.back().raw_coverage
          ? flutter::DlCoverageMode::kPlatformDefault
          : paint.coverage_mode);
  texture_contents->SetDeferApplyingOpacity(paint.HasColorFilter());

  Entity entity;
  entity.SetBlendMode(paint.blend_mode);
  entity.SetTransform(GetCurrentTransform());

  if (!paint.mask_blur_descriptor.has_value()) {
    entity.SetContents(
        paint.WithFilters(renderer_, std::move(texture_contents)));
    AddRenderEntityToCurrentPass(entity, false, own_geometry);
    return;
  }

  FillRectGeometry out_rect(Rect{});

  entity.SetContents(paint.WithFilters(
      renderer_,
      paint.mask_blur_descriptor->CreateMaskBlur(texture_contents, &out_rect)));
  AddRenderEntityToCurrentPass(entity);
}

size_t Canvas::GetClipHeight() const {
  return transform_stack_.back().clip_height;
}

void Canvas::DrawVertices(const std::shared_ptr<VerticesGeometry>& vertices,
                          BlendMode blend_mode,
                          const Paint& paint) {
  // Override the blend mode with kDestination in order to match the behavior
  // of Skia's SK_LEGACY_IGNORE_DRAW_VERTICES_BLEND_WITH_NO_SHADER flag, which
  // is enabled when the Flutter engine builds Skia.
  if (!paint.color_source) {
    blend_mode = BlendMode::kDst;
  }

  Entity entity;
  entity.SetTransform(GetCurrentTransform());
  entity.SetBlendMode(paint.blend_mode);

  // If there are no vertex colors.
  if (UseColorSourceContents(vertices, paint)) {
    AddRenderEntityWithFiltersToCurrentPass(entity, vertices.get(), paint);
    return;
  }

  // If the blend mode is destination don't bother to bind or create a texture.
  if (blend_mode == BlendMode::kDst) {
    auto contents = std::make_shared<VerticesSimpleBlendContents>();
    contents->SetBlendMode(blend_mode);
    contents->SetAlpha(paint.color.alpha);
    contents->SetGeometry(vertices);
    entity.SetContents(paint.WithFilters(renderer_, std::move(contents)));
    AddRenderEntityToCurrentPass(entity);
    return;
  }

  // If there is a texture, use this directly. Otherwise render the color
  // source to a texture.
  if (paint.color_source &&
      paint.color_source->type() == flutter::DlColorSourceType::kImage) {
    const flutter::DlImageColorSource* image_color_source =
        paint.color_source->asImage();
    FML_DCHECK(image_color_source);
    auto texture =
        image_color_source->image()->asImpellerImage()->GetCachedTexture(
            renderer_);
    FML_DCHECK(texture);
    auto x_tile_mode = static_cast<Entity::TileMode>(
        image_color_source->horizontal_tile_mode());
    auto y_tile_mode =
        static_cast<Entity::TileMode>(image_color_source->vertical_tile_mode());
    auto sampler_descriptor =
        skia_conversions::ToSamplerDescriptor(image_color_source->sampling());
    auto effect_transform = image_color_source->matrix();

    auto contents = std::make_shared<VerticesSimpleBlendContents>();
    contents->SetBlendMode(blend_mode);
    contents->SetAlpha(paint.color.alpha);
    contents->SetGeometry(vertices);
    contents->SetEffectTransform(effect_transform);
    contents->SetTexture(texture);
    contents->SetTileMode(x_tile_mode, y_tile_mode);
    contents->SetSamplerDescriptor(sampler_descriptor);

    entity.SetContents(paint.WithFilters(renderer_, std::move(contents)));
    AddRenderEntityToCurrentPass(entity);
    return;
  }

  auto src_paint = paint;
  src_paint.color = paint.color.WithAlpha(1.0);

  std::shared_ptr<ColorSourceContents> src_contents =
      src_paint.CreateContents(renderer_, vertices.get());

  // If the color source has an intrinsic size, then we use that to
  // create the src contents as a simplification. Otherwise we use
  // the extent of the texture coordinates to determine how large
  // the src contents should be. If neither has a value we fall back
  // to using the geometry coverage data.
  Rect src_coverage;
  auto size = src_contents->GetColorSourceSize();
  if (size.has_value()) {
    src_coverage = Rect::MakeXYWH(0, 0, size->width, size->height);
  } else {
    auto cvg = vertices->GetCoverage(Matrix{});
    FML_CHECK(cvg.has_value());
    auto texture_coverage = vertices->GetTextureCoordinateCoverage();
    if (texture_coverage.has_value()) {
      src_coverage =
          Rect::MakeOriginSize(texture_coverage->GetOrigin(),
                               texture_coverage->GetSize().Max({1, 1}));
    } else {
      // NOLINTNEXTLINE(bugprone-unchecked-optional-access)
      src_coverage = cvg.value();
    }
  }
  clip_geometry_.push_back(Geometry::MakeRect(Rect::Round(src_coverage)));
  src_contents =
      src_paint.CreateContents(renderer_, clip_geometry_.back().get());

  auto contents = std::make_shared<VerticesSimpleBlendContents>();
  contents->SetBlendMode(blend_mode);
  contents->SetAlpha(paint.color.alpha);
  contents->SetGeometry(vertices);
  contents->SetLazyTextureCoverage(src_coverage);
  contents->SetLazyTexture(
      [src_contents, src_coverage](
          const ContentContext& renderer) -> std::optional<Snapshot> {
        // Applying the src coverage as the coverage limit prevents the 1px
        // coverage pad from adding a border that is picked up by developer
        // specified UVs.
        return src_contents->RenderToSnapshot(
            renderer, {},
            {.coverage_limit = Rect::Round(src_coverage),
             .msaa_enabled = false,
             .coverage_expansion = 0,
             .depth_stencil_enabled = false,
             .exact_texture_extent = true});
      });
  entity.SetContents(paint.WithFilters(renderer_, std::move(contents)));
  AddRenderEntityToCurrentPass(entity);
}

void Canvas::DrawAtlas(const std::shared_ptr<AtlasContents>& atlas_contents,
                       const Paint& paint) {
  atlas_contents->SetAlpha(paint.color.alpha);

  Entity entity;
  entity.SetTransform(GetCurrentTransform());
  entity.SetBlendMode(paint.blend_mode);
  entity.SetContents(paint.WithFilters(renderer_, atlas_contents));

  AddRenderEntityToCurrentPass(entity);
}

/// Compositor Functionality
/////////////////////////////////////////

void Canvas::SetupRenderPass() {
  if (renderer_.UsesAvioCoverage()) {
    if (!renderer_.BeginAvioRasterFrame()) {
      rendering_failed_ = true;
      return;
    }
    avio_raster_frame_open_ = true;
    // Keep the exact selected 1x target. Destination reads end the prefix
    // pass and capture a bounded readable snapshot when the root is only a
    // framebuffer attachment; sampleable targets keep their direct view.
    requires_readback_ = false;
  }
  // One lease scope per replay. The cache ages once per raster frame (its
  // owner calls End), never per Canvas.
  FML_DCHECK(!render_target_scope_.has_value());
  render_target_scope_ = renderer_.GetRenderTargetCache()->BeginScope();
  ColorAttachment color0 = render_target_.GetColorAttachment(0);

  auto& stencil_attachment = render_target_.GetStencilAttachment();
  auto& depth_attachment = render_target_.GetDepthAttachment();
  if (!renderer_.UsesAvioCoverage() &&
      (!stencil_attachment.has_value() || !depth_attachment.has_value())) {
    // Setup a new root stencil with an optimal configuration if one wasn't
    // provided by the caller.
    render_target_.SetupDepthStencilAttachments(
        *renderer_.GetContext(),
        *renderer_.GetContext()->GetResourceAllocator(),
        color0.texture->GetSize(),
        renderer_.GetContext()->GetCapabilities()->SupportsOffscreenMSAA() &&
            color0.texture->GetTextureDescriptor().sample_count >
                SampleCount::kCount1,
        "ImpellerOnscreen", kDefaultStencilConfig);
  }

  // Set up the clear color of the root pass.
  color0.clear_color = Color::BlackTransparent();
  render_target_.SetColorAttachment(color0, 0);

  // If requires_readback is true, then there is a backdrop filter or emulated
  // advanced blend in the first save layer. This requires a readback, which
  // isn't supported by onscreen textures. To support this, we immediately begin
  // a second save layer with the same dimensions as the onscreen. When
  // rendering is completed, we must blit this saveLayer to the onscreen.
  if (requires_readback_) {
    auto entity_pass_target =
        CreateRenderTarget(renderer_,                  //
                           color0.texture->GetSize(),  //
                           /*clear_color=*/Color::BlackTransparent());
    render_passes_.push_back(
        LazyRenderingConfig(renderer_, std::move(entity_pass_target),
                            /*honor_declared_load_action=*/false));
  } else {
    auto entity_pass_target = std::make_unique<EntityPassTarget>(
        render_target_,                                                    //
        renderer_.GetDeviceCapabilities().SupportsReadFromResolve(),       //
        renderer_.GetDeviceCapabilities().SupportsImplicitResolvingMSAA()  //
    );
    // This is the one target the caller owns, so its declared load action is
    // authoritative: an embedder doing partial repaint declares `kLoad` to
    // keep the pixels it preserved outside the damage region.
    render_passes_.push_back(
        LazyRenderingConfig(renderer_, std::move(entity_pass_target),
                            /*honor_declared_load_action=*/true));
  }
}

void Canvas::SkipUntilMatchingRestore(size_t total_content_depth) {
  auto entry = CanvasStackEntry{};
  entry.skipping = true;
  entry.clip_depth = current_depth_ + total_content_depth;
  transform_stack_.push_back(entry);
}

void Canvas::Save(uint32_t total_content_depth) {
  if (IsSkipping()) {
    return SkipUntilMatchingRestore(total_content_depth);
  }

  auto entry = CanvasStackEntry{};
  entry.transform = transform_stack_.back().transform;
  entry.continuous_clip = transform_stack_.back().continuous_clip;
  entry.sample4_clip = transform_stack_.back().sample4_clip;
  entry.sample4_clip_complete = transform_stack_.back().sample4_clip_complete;
  entry.clip_depth = current_depth_ + total_content_depth;
  entry.distributed_opacity = transform_stack_.back().distributed_opacity;
  entry.raw_coverage = transform_stack_.back().raw_coverage;
  FML_DCHECK(entry.clip_depth <= transform_stack_.back().clip_depth)
      << entry.clip_depth << " <=? " << transform_stack_.back().clip_depth
      << " after allocating " << total_content_depth;
  entry.clip_height = transform_stack_.back().clip_height;
  entry.rendering_mode = Entity::RenderingMode::kDirect;
  transform_stack_.push_back(entry);
}

std::optional<Rect> Canvas::GetLocalCoverageLimit() {
  if (!clip_coverage_stack_.HasCoverage()) {
    // The current clip is empty. This means the pass texture won't be
    // visible, so skip it.
    return std::nullopt;
  }

  std::optional<Rect> maybe_current_clip_coverage =
      clip_coverage_stack_.CurrentClipCoverage();
  if (!maybe_current_clip_coverage.has_value()) {
    return std::nullopt;
  }

  Rect current_clip_coverage = maybe_current_clip_coverage.value();

  FML_CHECK(!render_passes_.empty());
  const LazyRenderingConfig& back_render_pass = render_passes_.back();
  std::shared_ptr<Texture> back_texture =
      back_render_pass.GetInlinePassContext()->GetTexture();
  if (!back_texture) {
    rendering_failed_ = true;
    return std::nullopt;
  }

  // The maximum coverage of the subpass. Subpasses textures should never
  // extend outside the parent pass texture or the current clip coverage.
  std::optional<Rect> maybe_coverage_limit =
      Rect::MakeOriginSize(
          GetGlobalPassPosition(),
          Size(back_render_pass.GetEntityPassTarget()
                   ->GetRenderTarget()
                   .GetContentRect()
                   .value_or(IRect::MakeSize(back_texture->GetSize()))
                   .GetSize()))
          .Intersection(current_clip_coverage);

  if (!maybe_coverage_limit.has_value() || maybe_coverage_limit->IsEmpty()) {
    return std::nullopt;
  }

  return maybe_coverage_limit->Intersection(
      Rect::MakeSize(render_target_.GetRenderTargetSize()));
}

void Canvas::SaveLayer(const Paint& requested_paint,
                       std::optional<Rect> bounds,
                       const flutter::DlImageFilter* backdrop_filter,
                       ContentBoundsPromise bounds_promise,
                       uint32_t total_content_depth,
                       bool can_distribute_opacity,
                       std::optional<int64_t> backdrop_id) {
  TRACE_EVENT0("flutter", "Canvas::saveLayer");
  Paint paint = requested_paint;
  if (transform_stack_.back().raw_coverage ||
      paint.blend_mode != BlendMode::kSrcOver) {
    paint.coverage_mode = flutter::DlCoverageMode::kPlatformDefault;
  }
  if (IsSkipping()) {
    return SkipUntilMatchingRestore(total_content_depth);
  }

  auto maybe_coverage_limit = GetLocalCoverageLimit();
  if (!maybe_coverage_limit.has_value()) {
    return SkipUntilMatchingRestore(total_content_depth);
  }
  auto coverage_limit = maybe_coverage_limit.value();

  if (can_distribute_opacity && !backdrop_filter &&
      Paint::CanApplyOpacityPeephole(paint) &&
      bounds_promise != ContentBoundsPromise::kMayClipContents) {
    Save(total_content_depth);
    transform_stack_.back().distributed_opacity *= paint.color.alpha;
    return;
  }

  std::shared_ptr<FilterContents> filter_contents = paint.WithImageFilter(
      renderer_, Rect(), transform_stack_.back().transform,
      Entity::RenderingMode::kSubpassPrependSnapshotTransform);

  std::optional<Rect> maybe_subpass_coverage = ComputeSaveLayerCoverage(
      bounds.value_or(Rect::MakeMaximum()),
      transform_stack_.back().transform,  //
      coverage_limit,                     //
      filter_contents,                    //
      /*flood_output_coverage=*/
      Entity::IsBlendModeDestructive(paint.blend_mode),  //
      /*flood_input_coverage=*/!!backdrop_filter ||
          (paint.color_filter &&
           paint.color_filter->modifies_transparent_black())  //
  );

  if (!maybe_subpass_coverage.has_value()) {
    return SkipUntilMatchingRestore(total_content_depth);
  }

  auto subpass_coverage = maybe_subpass_coverage.value();

  const bool raw_coverage =
      transform_stack_.back().raw_coverage ||
      paint.coverage_mode == flutter::DlCoverageMode::kExternalLinearBackdrop;
  if (raw_coverage) {
    // Analytic AA uses derivatives evaluated on 2x2 fragment quads. Retain
    // their physical origin as well as pixel phase when changing targets.
    subpass_coverage =
        Rect::MakeLTRB(std::floor(subpass_coverage.GetLeft() / 2) * 2,
                       std::floor(subpass_coverage.GetTop() / 2) * 2,
                       std::ceil(subpass_coverage.GetRight() / 2) * 2,
                       std::ceil(subpass_coverage.GetBottom() / 2) * 2);
  }

  // When an image filter is present, clamp to avoid flicking due to nearest
  // sampled image. For other cases, round out to ensure than any geometry is
  // not cut off.
  //
  // See also this bug: https://github.com/flutter/flutter/issues/144213
  //
  // TODO(jonahwilliams): this could still round out for filters that use decal
  // sampling mode.
  ISize subpass_size;
  bool did_round_out = false;
  Point coverage_origin_adjustment = Point{0, 0};
  if (paint.image_filter && !raw_coverage) {
    subpass_size = ISize(subpass_coverage.GetSize());
  } else {
    did_round_out = true;
    subpass_size =
        static_cast<ISize>(IRect::RoundOut(subpass_coverage).GetSize());
    // If rounding out, adjust the coverage to account for the subpixel shift.
    coverage_origin_adjustment =
        Point(subpass_coverage.GetLeftTop().x -
                  std::floor(subpass_coverage.GetLeftTop().x),
              subpass_coverage.GetLeftTop().y -
                  std::floor(subpass_coverage.GetLeftTop().y));
  }
  if (subpass_size.IsEmpty()) {
    return SkipUntilMatchingRestore(total_content_depth);
  }

  // When there are scaling filters present, these contents may exceed the
  // maximum texture size. Perform a clamp here, which may cause rendering
  // artifacts.
  subpass_size = subpass_size.Min(renderer_.GetContext()
                                      ->GetCapabilities()
                                      ->GetMaximumRenderPassAttachmentSize());

  // Backdrop filter state, ignored if there is no BDF.
  std::shared_ptr<FilterContents> backdrop_filter_contents;
  Point local_position = Point(0, 0);
  if (backdrop_filter) {
    local_position = subpass_coverage.GetOrigin() - GetGlobalPassPosition();

    std::shared_ptr<Texture> input_texture;

    // If the backdrop ID is not nullopt and there is more than one usage
    // of it in the current scene, cache the backdrop texture and remove it from
    // the current entity pass flip.
    bool will_cache_backdrop_texture = false;
    BackdropData* backdrop_data = nullptr;
    // If we've reached this point, there is at least one backdrop filter. But
    // potentially more if there is a backdrop id. We may conditionally set this
    // to a higher value in the if block below.
    size_t backdrop_count = 1;
    if (backdrop_id.has_value()) {
      std::unordered_map<int64_t, BackdropData>::iterator backdrop_data_it =
          backdrop_data_.find(backdrop_id.value());
      if (backdrop_data_it != backdrop_data_.end()) {
        backdrop_data = &backdrop_data_it->second;
        will_cache_backdrop_texture =
            backdrop_data_it->second.backdrop_count > 1;
        backdrop_count = backdrop_data_it->second.backdrop_count;
      }
    }

    const bool has_cached_prefix =
        will_cache_backdrop_texture &&
        (renderer_.UsesAvioCoverage() ? backdrop_data->frozen_prefix.has_value()
                                      : backdrop_data->texture_slot != nullptr);
    if (!has_cached_prefix) {
      backdrop_count_ -= backdrop_count;

      // The onscreen texture can be flipped to if:
      // 1. The device supports framebuffer fetch
      // 2. There are no more backdrop filters
      // 3. The current render pass is for the onscreen pass.
      const bool should_use_onscreen =
          renderer_.GetDeviceCapabilities().SupportsFramebufferFetch() &&
          backdrop_count_ == 0 && render_passes_.size() == 1u;
      input_texture = FlipBackdrop(
          GetGlobalPassPosition(),                                //
          /*should_remove_texture=*/will_cache_backdrop_texture,  //
          /*should_use_onscreen=*/should_use_onscreen             //
      );
      if (!input_texture) {
        // The failed save still owns its matching Restore.
        rendering_failed_ = true;
        SkipUntilMatchingRestore(total_content_depth);
        return;
      }

      if (will_cache_backdrop_texture) {
        if (renderer_.UsesAvioCoverage()) {
          const auto& source =
              render_passes_.back().GetEntityPassTarget()->GetRenderTarget();
          const Rect needed =
              !backdrop_data->requires_full_backdrop &&
                      backdrop_data->required_input_coverage
                  ? backdrop_data->required_input_coverage->Shift(
                        -GetGlobalPassPosition())
                  : Rect::MakeSize(source.GetContentRect()
                                       .value_or(IRect::MakeSize(
                                           source.GetRenderTargetSize()))
                                       .GetSize());
          backdrop_data->frozen_prefix =
              canvas_internal::CaptureCoverageBackdrop(
                  renderer_, source, needed,
                  render_passes_.back().GetOpaqueCoverage().GetOpaqueRect());
          if (!backdrop_data->frozen_prefix) {
            rendering_failed_ = true;
            SkipUntilMatchingRestore(total_content_depth);
            return;
          }
          input_texture = backdrop_data->frozen_prefix->texture;
        } else {
          backdrop_data->texture_slot = input_texture;
        }
      }
    } else {
      input_texture = renderer_.UsesAvioCoverage()
                          ? backdrop_data->frozen_prefix->texture
                          : backdrop_data->texture_slot;
    }

    FilterInput::Ref input;
    if (renderer_.UsesAvioCoverage()) {
      std::optional<Snapshot> snapshot;
      if (will_cache_backdrop_texture) {
        snapshot = backdrop_data->frozen_prefix;
      } else {
        const auto& source =
            render_passes_.back().GetEntityPassTarget()->GetRenderTarget();
        std::optional<Rect> needed;
        flutter::DlIRect input_bounds;
        if (!BackdropFilterRequiresFullInput(backdrop_filter) &&
            subpass_coverage.IsFinite() &&
            backdrop_filter->get_input_device_bounds(
                flutter::DlIRect::RoundOut(subpass_coverage),
                transform_stack_.back().transform, input_bounds)) {
          needed = Rect::Make(input_bounds).Shift(-GetGlobalPassPosition());
        }
        snapshot = ReadableCoverageSnapshot(renderer_, source, needed);
      }
      if (!snapshot) {
        rendering_failed_ = true;
        SkipUntilMatchingRestore(total_content_depth);
        return;
      }
      input = FilterInput::Make(*snapshot);
    } else {
      input = FilterInput::Make(std::move(input_texture));
    }
    backdrop_filter_contents =
        WrapInput(renderer_, backdrop_filter, std::move(input));
    backdrop_filter_contents->SetEffectTransform(
        transform_stack_.back().transform.Basis());
    backdrop_filter_contents->SetRenderingMode(
        transform_stack_.back().transform.HasTranslation()
            ? Entity::RenderingMode::kSubpassPrependSnapshotTransform
            : Entity::RenderingMode::kSubpassAppendSnapshotTransform);

    if (will_cache_backdrop_texture) {
      FML_DCHECK(backdrop_data);
      // If all filters on the shared backdrop layer are equal, process the
      // layer once.
      if (backdrop_data->all_filters_equal &&
          !backdrop_data->shared_filter_snapshot.has_value()) {
        // TODO(157110): compute minimum input hint.
        backdrop_data->shared_filter_snapshot =
            backdrop_filter_contents->RenderToSnapshot(renderer_, {}, {});
      }

      std::optional<Snapshot> maybe_snapshot =
          backdrop_data->shared_filter_snapshot;
      if (maybe_snapshot.has_value()) {
        const Snapshot& snapshot = maybe_snapshot.value();
        std::shared_ptr<TextureContents> contents = TextureContents::MakeRect(
            subpass_coverage.Shift(-GetGlobalPassPosition()));
        auto scaled =
            subpass_coverage.TransformBounds(snapshot.transform.Invert());
        contents->SetTexture(snapshot.texture);
        contents->SetResourceOwner(snapshot.resource_owner);
        contents->SetCapturedOpaqueTexels(snapshot.GetCapturedOpaqueRect());
        contents->SetImmutableCapturedBackdrop(
            snapshot.IsImmutableCapturedBackdrop());
        contents->SetSourceRect(scaled);
        contents->SetSamplerDescriptor(snapshot.sampler_descriptor);

        // This backdrop entity sets a depth value as it is written to the newly
        // flipped backdrop and not into a new saveLayer.
        Entity backdrop_entity;
        backdrop_entity.SetContents(std::move(contents));
        backdrop_entity.SetClipDepth(++current_depth_);
        backdrop_entity.SetBlendMode(paint.blend_mode);

        auto pass = GetCurrentRenderPass();
        if (pass && !backdrop_entity.Render(renderer_, *pass)) {
          rendering_failed_ = true;
        } else if (pass) {
          render_passes_.back().GetOpaqueCoverage().RecordDraw(
              backdrop_entity.GetBlendMode());
        }
        Save(total_content_depth);
        return;
      }
    }
  }

  // When applying a save layer, absorb any pending distributed opacity.
  Paint paint_copy = paint;
  paint_copy.color.alpha *= transform_stack_.back().distributed_opacity;
  transform_stack_.back().distributed_opacity = 1.0;

  render_passes_.push_back(LazyRenderingConfig(
      renderer_,                                    //
      CreateRenderTarget(renderer_,                 //
                         subpass_size,              //
                         Color::BlackTransparent()  //
                         ),                         //
      /*honor_declared_load_action=*/false          //
      ));
  save_layer_state_.push_back(SaveLayerState{
      paint_copy, subpass_coverage.Shift(-coverage_origin_adjustment)});

  CanvasStackEntry entry;
  entry.transform = transform_stack_.back().transform;
  entry.clip_depth = current_depth_ + total_content_depth;
  FML_DCHECK(entry.clip_depth <= transform_stack_.back().clip_depth)
      << entry.clip_depth << " <=? " << transform_stack_.back().clip_depth
      << " after allocating " << total_content_depth;
  entry.clip_height = transform_stack_.back().clip_height;
  entry.rendering_mode = Entity::RenderingMode::kSubpassAppendSnapshotTransform;
  entry.did_round_out = did_round_out;
  entry.raw_coverage =
      transform_stack_.back().raw_coverage ||
      paint.coverage_mode == flutter::DlCoverageMode::kExternalLinearBackdrop;
  transform_stack_.emplace_back(entry);

  // Start non-collapsed subpasses with a fresh clip coverage stack limited by
  // the subpass coverage. This is important because image filters applied to
  // save layers may transform the subpass texture after it's rendered,
  // causing parent clip coverage to get misaligned with the actual area that
  // the subpass will affect in the parent pass.
  clip_coverage_stack_.PushSubpass(subpass_coverage, GetClipHeight());

  if (!backdrop_filter_contents) {
    return;
  }

  // Render the backdrop entity.
  Entity backdrop_entity;
  backdrop_entity.SetContents(std::move(backdrop_filter_contents));
  backdrop_entity.SetTransform(
      Matrix::MakeTranslation(Vector3(-local_position)));
  backdrop_entity.SetClipDepth(std::numeric_limits<uint32_t>::max());
  auto pass = GetCurrentRenderPass();
  if (pass && !backdrop_entity.Render(renderer_, *pass)) {
    rendering_failed_ = true;
  }
}

bool Canvas::Restore() {
  FML_DCHECK(transform_stack_.size() > 0);
  if (transform_stack_.size() == 1) {
    return false;
  }

  // This check is important to make sure we didn't exceed the depth
  // that the clips were rendered at while rendering any of the
  // rendering ops. It is OK for the current depth to equal the
  // outgoing clip depth because that means the clipping would have
  // been successful up through the last rendering op, but it cannot
  // be greater.
  // Also, we bump the current rendering depth to the outgoing clip
  // depth so that future rendering operations are not clipped by
  // any of the pixels set by the expiring clips. It is OK for the
  // estimates used to determine the clip depth in save/saveLayer
  // to be overly conservative, but we need to jump the depth to
  // the clip depth so that the next rendering op will get a
  // larger depth (it will pre-increment the current_depth_ value).
  FML_DCHECK(current_depth_ <= transform_stack_.back().clip_depth)
      << current_depth_ << " <=? " << transform_stack_.back().clip_depth;
  current_depth_ = transform_stack_.back().clip_depth;

  if (IsSkipping()) {
    transform_stack_.pop_back();
    return true;
  }

  if (transform_stack_.back().rendering_mode ==
          Entity::RenderingMode::kSubpassAppendSnapshotTransform ||
      transform_stack_.back().rendering_mode ==
          Entity::RenderingMode::kSubpassPrependSnapshotTransform) {
    auto lazy_render_pass = std::move(render_passes_.back());
    render_passes_.pop_back();
    // Force the render pass to be constructed if it never was.
    if (!lazy_render_pass.GetInlinePassContext()->GetRenderPass()) {
      rendering_failed_ = true;
    }

    SaveLayerState save_layer_state = save_layer_state_.back();
    save_layer_state_.pop_back();
    auto global_pass_position = GetGlobalPassPosition();

    auto subpass_texture =
        lazy_render_pass.GetInlinePassContext()->GetTexture();
    const RenderTarget subpass_target =
        lazy_render_pass.GetEntityPassTarget()->GetRenderTarget();
    const bool ended = lazy_render_pass.GetInlinePassContext()->EndPass();
    if (!subpass_texture || !ended) {
      rendering_failed_ = true;
      clip_coverage_stack_.PopSubpass();
      transform_stack_.pop_back();
      return true;
    }
    clip_coverage_stack_.PopSubpass();
    std::shared_ptr<Contents> contents = CreateContentsForSubpassTarget(
        renderer_, save_layer_state.paint, subpass_target,
        Matrix::MakeTranslation(Vector3{-global_pass_position}) *
            transform_stack_.back().transform);

    // Round the subpass texture position for pixel alignment with the parent
    // pass render target. By default, we draw subpass textures with nearest
    // sampling, so aligning here is important for avoiding visual nearest
    // sampling errors caused by limited floating point precision when
    // straddling a half pixel boundary.
    Point subpass_texture_position;
    if (transform_stack_.back().did_round_out) {
      // Subpass coverage was rounded out, origin potentially moved "down" by
      // as much as a pixel.
      subpass_texture_position =
          (save_layer_state.coverage.GetOrigin() - global_pass_position)
              .Floor();
    } else {
      // Subpass coverage was truncated. Pick the closest phyiscal pixel.
      subpass_texture_position =
          (save_layer_state.coverage.GetOrigin() - global_pass_position)
              .Round();
    }

    Entity element_entity;
    element_entity.SetClipDepth(++current_depth_);
    element_entity.SetContents(std::move(contents));
    element_entity.SetBlendMode(save_layer_state.paint.blend_mode);
    element_entity.SetTransform(
        Matrix::MakeTranslation(Vector3(subpass_texture_position)));

    if (element_entity.GetBlendMode() > Entity::kLastPipelineBlendMode) {
      if (renderer_.GetDeviceCapabilities().SupportsFramebufferFetch()) {
        ApplyFramebufferBlend(element_entity);
      } else {
        // End the active pass and flush the buffer before rendering "advanced"
        // blends. Advanced blends work by binding the current render target
        // texture as an input ("destination"), blending with a second texture
        // input ("source"), writing the result to an intermediate texture, and
        // finally copying the data from the intermediate texture back to the
        // render target texture. And so all of the commands that have written
        // to the render target texture so far need to execute before it's bound
        // for blending (otherwise the blend pass will end up executing before
        // all the previous commands in the active pass).
        auto input_texture = FlipBackdrop(GetGlobalPassPosition());
        if (!input_texture) {
          rendering_failed_ = true;
          transform_stack_.pop_back();
          return true;
        }

        FilterInput::Ref destination_input;
        if (renderer_.UsesAvioCoverage()) {
          auto snapshot = ReadableCoverageSnapshot(
              renderer_,
              render_passes_.back().GetEntityPassTarget()->GetRenderTarget(),
              element_entity.GetCoverage(),
              element_entity.GetTransform().Invert());
          if (!snapshot) {
            rendering_failed_ = true;
            transform_stack_.pop_back();
            return true;
          }
          destination_input = FilterInput::Make(*snapshot);
        } else {
          destination_input = FilterInput::Make(
              input_texture, element_entity.GetTransform().Invert());
        }
        FilterInput::Vector inputs = {
            std::move(destination_input),
            FilterInput::Make(element_entity.GetContents())};
        auto contents = ColorFilterContents::MakeBlend(
            element_entity.GetBlendMode(), inputs);
        contents->SetCoverageHint(element_entity.GetCoverage());
        element_entity.SetContents(std::move(contents));
        element_entity.SetBlendMode(BlendMode::kSrc);
      }
    }

    auto pass = GetCurrentRenderPass();
    if (pass) {
      pass->SetAvioContinuousClip(
          transform_stack_[transform_stack_.size() - 2].continuous_clip);
      pass->SetAvioSample4Clip(
          transform_stack_[transform_stack_.size() - 2].sample4_clip,
          transform_stack_[transform_stack_.size() - 2].sample4_clip_complete);
      pass->SetDrawCoverage(element_entity.GetCoverage());
      RecordCoverageDraw(renderer_, element_entity, *pass);
      if (!element_entity.Render(renderer_, *pass)) {
        rendering_failed_ = true;
      } else {
        // Filtered layer alpha is unknown unless its owning source explicitly
        // supplies a certificate. SrcOver preserves an opaque parent; other
        // unknown layer operators must discard the certificate.
        render_passes_.back().GetOpaqueCoverage().RecordDraw(
            save_layer_state.paint.blend_mode);
      }
    }
    transform_stack_.pop_back();

    // We don't need to restore clips if a saveLayer was performed, as the clip
    // state is per render target, and no more rendering operations will be
    // performed as the render target workloaded is completed in the restore.
    return true;
  }

  size_t num_clips = transform_stack_.back().num_clips;
  transform_stack_.pop_back();

  if (num_clips > 0) {
    EntityPassClipStack::ClipStateResult clip_state_result =
        clip_coverage_stack_.RecordRestore(GetGlobalPassPosition(),
                                           GetClipHeight());

    // Clip restores are never required with depth based clipping.
    FML_DCHECK(!clip_state_result.should_render);
    if (clip_state_result.clip_did_change) {
      // We only need to update the pass scissor if the clip state has changed.
      if (auto pass = GetCurrentRenderPass()) {
        SetClipScissor(clip_coverage_stack_.CurrentClipCoverage(), *pass,
                       GetGlobalPassPosition());
      }
    }
  }

  return true;
}

bool Canvas::AttemptBlurredTextOptimization(
    const std::shared_ptr<TextFrame>& text_frame,
    const std::shared_ptr<TextContents>& text_contents,
    Entity& entity,
    const Paint& paint) {
  // Raw masks cannot share cached shadows with optically adjusted text.
  if (transform_stack_.back().raw_coverage ||
      !paint.mask_blur_descriptor.has_value() ||  //
      paint.image_filter != nullptr ||            //
      paint.color_filter != nullptr ||            //
      paint.invert_colors) {
    return false;
  }

  // TODO(bdero): This mask blur application is a hack. It will always wind up
  //              doing a gaussian blur that affects the color source itself
  //              instead of just the mask. The color filter text support
  //              needs to be reworked in order to interact correctly with
  //              mask filters.
  //              https://github.com/flutter/flutter/issues/133297
  std::shared_ptr<FilterContents> filter =
      paint.mask_blur_descriptor->CreateMaskBlur(
          FilterInput::Make(text_contents),
          /*is_solid_color=*/true, GetCurrentTransform());

  std::optional<Glyph> maybe_glyph = text_frame->AsSingleGlyph();
  int64_t identifier = maybe_glyph.has_value()
                           ? maybe_glyph.value().index
                           : reinterpret_cast<int64_t>(text_frame.get());
  TextShadowCache::TextShadowCacheKey cache_key(
      /*p_max_basis=*/entity.GetTransform().GetMaxBasisLengthXY(),
      /*p_identifier=*/identifier,
      /*p_is_single_glyph=*/maybe_glyph.has_value(),
      /*p_font=*/text_frame->GetFont(),
      /*p_sigma=*/paint.mask_blur_descriptor->sigma,
      /*p_color=*/paint.color);

  std::optional<Entity> result = renderer_.GetTextShadowCache().Lookup(
      renderer_, entity, filter, cache_key);
  if (result.has_value()) {
    AddRenderEntityToCurrentPass(result.value(), /*reuse_depth=*/false);
    return true;
  } else {
    return false;
  }
}

// If the text point size * max basis XY is larger than this value,
// render the text as paths (if available) for faster and higher
// fidelity rendering. This is a somewhat arbitrary cutoff
static constexpr Scalar kMaxTextScale = 250;

void Canvas::DrawTextFrame(const std::shared_ptr<TextFrame>& text_frame,
                           Point position,
                           const Paint& paint) {
  Scalar max_scale = GetCurrentTransform().GetMaxBasisLengthXY();
  if (max_scale * text_frame->GetFont().GetMetrics().point_size >
      kMaxTextScale) {
    fml::StatusOr<flutter::DlPath> path = text_frame->GetPath();
    if (path.ok()) {
      Save(1);
      Concat(Matrix::MakeTranslation(position));
      DrawPath(path.value(), paint);
      Restore();
      return;
    }
  }

  Entity entity;
  entity.SetClipDepth(GetClipHeight());
  entity.SetBlendMode(paint.blend_mode);

  auto text_contents = std::make_shared<TextContents>();
  text_contents->SetTextFrame(text_frame);
  text_contents->SetRawCoverage(transform_stack_.back().raw_coverage);
  text_contents->SetPosition(position);
  text_contents->SetScreenTransform(GetCurrentTransform());
  text_contents->SetForceTextColor(paint.mask_blur_descriptor.has_value());
  text_contents->SetColor(paint.color);
  text_contents->SetTextProperties(paint.color, paint.GetStroke());

  entity.SetTransform(GetCurrentTransform().Translate(position));

  if (AttemptBlurredTextOptimization(text_frame, text_contents, entity,
                                     paint)) {
    return;
  }

  entity.SetContents(paint.WithFilters(renderer_, std::move(text_contents)));
  AddRenderEntityToCurrentPass(entity, false);
}

void Canvas::AddRenderSDFEntityToCurrentPass(
    const Paint& paint,
    UberSDFParameters params,
    bool reuse_depth,
    const std::optional<Matrix>& shape_transform) {
  Matrix transform = GetCurrentTransform();
  if (shape_transform.has_value()) {
    transform = transform * shape_transform.value();
  }

  Entity entity;
  entity.SetTransform(transform);
  entity.SetBlendMode(paint.blend_mode);

  if (paint.color_source && !shape_transform.has_value() &&
      !paint.image_filter &&
      SDFFillRectContainsVisibleClip(params, transform)) {
    // Every pixel the clip lets through has its center at least half a pixel
    // inside the rect, where the SDF mask is exactly 1: the mask carries no
    // information. Draw the color source directly under the clip, as
    // drawPaint does, with no mask, no snapshots and no blend target. No
    // shape edge is inside the clip, so antialiasing is unchanged. A
    // per-draw image filter is excluded: it moves or spreads the rect's
    // edges into the clip after this test, and those edges need the mask.
    FillRectGeometry rect_geometry(Rect::MakeLTRB(
        params.center.x - params.size.x, params.center.y - params.size.y,
        params.center.x + params.size.x, params.center.y + params.size.y));
    AddRenderEntityWithFiltersToCurrentPass(entity, &rect_geometry, paint,
                                            reuse_depth);
    return;
  }

  // Linear and radial gradients are shaded inside UberSDF itself. Any other
  // color source is blended through a white SDF mask below.
  if (paint.color_source) {
    params.gradient = CreateUberSDFGradientParameters(
        renderer_, *paint.color_source, shape_transform);
  }
  const bool blend_color_source =
      paint.color_source && !params.gradient.has_value();
  if (blend_color_source) {
    // Since we are going to use BlendMode::kSrcIn to implement the color_source
    // the SDF portion of the blend should just be solid white to get the
    // correct color from the color_source.
    params.color = Color::White();
  }
  auto deferred_geometry = AvioContinuousClip::Geometry(params);
  const bool defer_geometry =
      deferred_geometry &&
      renderer_.GetContext()->GetAvioAntialiasingConfig().RequestsContinuous(
          deferred_geometry->shape_class) &&
      !paint.image_filter && !paint.mask_blur_descriptor &&
      (blend_color_source || paint.color_filter || paint.invert_colors ||
       paint.blend_mode > Entity::kLastPipelineBlendMode);
  if (!defer_geometry) {
    deferred_geometry.reset();
  }
  auto geometry = std::make_unique<UberSDFGeometry>(params);
  auto contents = UberSDFContents::Make(params, std::move(geometry));
  contents->SetDeferGeometryCoverage(defer_geometry);
  const bool raw_coverage = transform_stack_.back().raw_coverage;
  const auto coverage_mode =
      raw_coverage ? flutter::DlCoverageMode::kExternalLinearBackdrop
      : paint.blend_mode == BlendMode::kSrcOver
          ? paint.coverage_mode
          : flutter::DlCoverageMode::kPlatformDefault;
  contents->SetCoverageMode(coverage_mode);
  // A gradient shaded here takes the coverage transfer in the shader, like a
  // solid color; only the blended color-source path defers it.
  const bool defer_coverage = raw_coverage || blend_color_source ||
                              paint.color_filter || paint.invert_colors ||
                              paint.image_filter ||
                              paint.mask_blur_descriptor.has_value();
  contents->SetDeferCoverageTransform(defer_coverage);
  const Geometry* geom = contents->GetGeometry();

  if (blend_color_source) {
    // UberSDF cannot shade this color source, so we blend the SDF mask with
    // it.
    Paint source_paint = paint;
    source_paint.coverage_mode = flutter::DlCoverageMode::kPlatformDefault;
    std::shared_ptr<ColorSourceContents> color_source_contents =
        source_paint.CreateContents(renderer_, geom, shape_transform);
    // Each input is one draw over the SDF quad, and the analytic SDF masks
    // the quad's edges, so multisampling and depth/stencil carry no
    // information: snapshot both single-sample without depth/stencil (12
    // instead of 84 bytes per pixel with the blend target).
    std::shared_ptr<Contents> final_contents = ColorFilterContents::MakeBlend(
        BlendMode::kSrcIn,
        {FilterInput::Make(std::move(contents), /*msaa_enabled=*/false,
                           /*depth_stencil_enabled=*/false),
         FilterInput::Make(color_source_contents, /*msaa_enabled=*/false,
                           /*depth_stencil_enabled=*/false)});

    Paint new_paint = paint;
    new_paint.color_source = nullptr;
    AddRenderEntityWithFiltersToCurrentPass(
        entity, geom, new_paint, reuse_depth,
        /*override_contents=*/
        std::move(final_contents), deferred_geometry);
  } else {
    Paint final_paint = paint;
    if (!defer_coverage) {
      // The analytic shader already owns the final mask and performs the
      // transfer directly. Never wrap it in a second conversion.
      final_paint.coverage_mode = flutter::DlCoverageMode::kPlatformDefault;
    }
    AddRenderEntityWithFiltersToCurrentPass(
        entity, geom, final_paint, reuse_depth,
        /*override_contents=*/
        std::move(contents), deferred_geometry);
  }
}

void Canvas::AddRenderEntityWithFiltersToCurrentPass(
    Entity& entity,
    const Geometry* geometry,
    const Paint& requested_paint,
    bool reuse_depth,
    std::shared_ptr<Contents> override_contents,
    std::optional<AvioContinuousClip> continuous_geometry) {
  const bool resolve_coverage =
      !transform_stack_.back().raw_coverage &&
      requested_paint.blend_mode == BlendMode::kSrcOver &&
      requested_paint.coverage_mode ==
          flutter::DlCoverageMode::kExternalLinearBackdrop;
  Paint paint = requested_paint;
  // Image color sources and filters must produce an unconverted mask here.
  paint.coverage_mode = flutter::DlCoverageMode::kPlatformDefault;
  auto submit = [&]() {
    if (resolve_coverage) {
      entity.SetContents(
          std::make_shared<ExternalCoverageContents>(entity.GetContents()));
    }
    AddRenderEntityToCurrentPass(entity, reuse_depth, continuous_geometry);
  };
  std::shared_ptr<ColorSourceContents> color_source_contents;
  std::shared_ptr<Contents> contents;
  if (override_contents) {
    contents = std::move(override_contents);
  } else {
    color_source_contents = paint.CreateContents(renderer_, geometry);
    contents = color_source_contents;
  }

  if (!paint.color_filter && !paint.invert_colors && !paint.image_filter &&
      !paint.mask_blur_descriptor.has_value()) {
    entity.SetContents(std::move(contents));
    submit();
    return;
  }

  // Attempt to apply the color filter on the CPU first.
  // Note: This is not just an optimization; some color sources rely on
  //       CPU-applied color filters to behave properly.
  bool needs_color_filter = paint.color_filter || paint.invert_colors;
  if (needs_color_filter &&
      contents->ApplyColorFilter([&](Color color) -> Color {
        if (paint.color_filter) {
          color = GetCPUColorFilterProc(paint.color_filter)(color);
        }
        if (paint.invert_colors) {
          color = color.ApplyColorMatrix(kColorInversion);
        }
        return color;
      })) {
    needs_color_filter = false;
  }

  bool can_apply_mask_filter = geometry->CanApplyMaskFilter();

  if (can_apply_mask_filter && paint.mask_blur_descriptor.has_value()) {
    // If there's a mask blur and we need to apply the color filter on the GPU,
    // we need to be careful to only apply the color filter to the source
    // colors. CreateMaskBlur is able to handle this case.
    FML_DCHECK(color_source_contents) << "Mask blur is only supported when no "
                                         "override contents are provided.";
    FillRectGeometry out_rect(Rect{});
    auto filter = paint.mask_blur_descriptor->CreateMaskBlur(
        paint, renderer_, geometry, color_source_contents, needs_color_filter,
        &out_rect);
    entity.SetContents(std::move(filter));
    submit();
    return;
  }

  std::shared_ptr<Contents> contents_copy = std::move(contents);

  // Image input types will directly set their color filter,
  // if any. See `TiledTextureContents.SetColorFilter`.
  if (needs_color_filter &&
      (!paint.color_source ||
       paint.color_source->type() != flutter::DlColorSourceType::kImage)) {
    if (paint.color_filter) {
      contents_copy = WrapWithGPUColorFilter(
          paint.color_filter, FilterInput::Make(std::move(contents_copy)),
          ColorFilterContents::AbsorbOpacity::kYes);
    }
    if (paint.invert_colors) {
      contents_copy =
          WrapWithInvertColors(FilterInput::Make(std::move(contents_copy)),
                               ColorFilterContents::AbsorbOpacity::kYes);
    }
  }

  if (paint.image_filter) {
    std::shared_ptr<FilterContents> filter =
        WrapInput(renderer_, paint.image_filter,
                  FilterInput::Make(std::move(contents_copy)));
    filter->SetRenderingMode(Entity::RenderingMode::kDirect);
    entity.SetContents(filter);
    submit();
    return;
  }

  entity.SetContents(std::move(contents_copy));
  submit();
}

void Canvas::AddRenderEntityToCurrentPass(
    Entity& entity,
    bool reuse_depth,
    std::optional<AvioContinuousClip> continuous_geometry) {
  if (IsSkipping()) {
    return;
  }

  entity.SetTransform(
      Matrix::MakeTranslation(Vector3(-GetGlobalPassPosition())) *
      entity.GetTransform());
  entity.SetInheritedOpacity(transform_stack_.back().distributed_opacity);
  const auto alpha_blend = entity.GetBlendMode();
  const auto& alpha_target =
      render_passes_.back().GetEntityPassTarget()->GetRenderTarget();
  const auto alpha_bounds = Rect::Make(alpha_target.GetContentRect().value_or(
      IRect::MakeSize(alpha_target.GetRenderTargetSize())));
  std::optional<Rect> opaque_overwrite;
  if (!continuous_geometry && !transform_stack_.back().continuous_clip &&
      !transform_stack_.back().sample4_clip &&
      transform_stack_.back().sample4_clip_complete &&
      transform_stack_.back().num_clips == 0u) {
    const auto background =
        entity.AsBackgroundColor(ISize(alpha_bounds.GetSize()));
    if (background && background->alpha == 1.f) {
      opaque_overwrite = alpha_bounds;
    }
  }
  if (entity.GetBlendMode() == BlendMode::kSrcOver &&
      !HasAvioDirect1xScopeProof() &&
      entity.GetContents()->IsOpaque(entity.GetTransform())) {
    entity.SetBlendMode(BlendMode::kSrc);
  }

  // If the entity covers the current render target and is a solid color, then
  // conditionally update the backdrop color to its solid color value blended
  // with the current backdrop.
  if (render_passes_.back().IsApplyingClearColor() && !continuous_geometry &&
      !transform_stack_.back().continuous_clip &&
      !transform_stack_.back().sample4_clip &&
      transform_stack_.back().num_clips == 0u) {
    auto texture = render_passes_.back().GetInlinePassContext()->GetTexture();
    if (!texture) {
      rendering_failed_ = true;
      return;
    }
    const auto& target =
        render_passes_.back().GetEntityPassTarget()->GetRenderTarget();
    std::optional<Color> maybe_color = entity.AsBackgroundColor(
        target.GetContentRect()
            .value_or(IRect::MakeSize(texture->GetSize()))
            .GetSize());
    if (maybe_color.has_value()) {
      Color color = maybe_color.value();
      RenderTarget& render_target = render_passes_.back()
                                        .GetInlinePassContext()
                                        ->GetPassTarget()
                                        .GetRenderTarget();
      ColorAttachment attachment = render_target.GetColorAttachment(0);
      // Attachment.clear color needs to be premultiplied at all times, but the
      // Color::Blend function requires unpremultiplied colors.
      attachment.clear_color = attachment.clear_color.Unpremultiply()
                                   .Blend(color, entity.GetBlendMode())
                                   .Premultiply();
      render_target.SetColorAttachment(attachment, 0u);
      render_passes_.back().GetOpaqueCoverage().RecordClear(
          LoadAction::kClear, attachment.clear_color.alpha, alpha_bounds);
      return;
    }
  }
  if (!reuse_depth) {
    ++current_depth_;
  }

  // We can render at a depth up to and including the depth of the currently
  // active clips and we will still be clipped out, but we cannot render at
  // a depth that is greater than the current clips or we will not be clipped.
  FML_DCHECK(current_depth_ <= transform_stack_.back().clip_depth)
      << current_depth_ << " <=? " << transform_stack_.back().clip_depth;
  entity.SetClipDepth(current_depth_);

  if (entity.GetBlendMode() > Entity::kLastPipelineBlendMode) {
    if (renderer_.GetDeviceCapabilities().SupportsFramebufferFetch()) {
      ApplyFramebufferBlend(entity);
    } else {
      // End the active pass and flush the buffer before rendering "advanced"
      // blends. Advanced blends work by binding the current render target
      // texture as an input ("destination"), blending with a second texture
      // input ("source"), writing the result to an intermediate texture, and
      // finally copying the data from the intermediate texture back to the
      // render target texture. And so all of the commands that have written
      // to the render target texture so far need to execute before it's bound
      // for blending (otherwise the blend pass will end up executing before
      // all the previous commands in the active pass).
      auto input_texture = FlipBackdrop(GetGlobalPassPosition(),  //
                                        /*should_remove_texture=*/false,
                                        /*should_use_onscreen=*/false,
                                        /*post_depth_increment=*/true);
      if (!input_texture) {
        return;
      }

      // The coverage hint tells the rendered Contents which portion of the
      // rendered output will actually be used, and so we set this to the
      // current clip coverage (which is the max clip bounds). The contents may
      // optionally use this hint to avoid unnecessary rendering work.
      auto element_coverage_hint = entity.GetContents()->GetCoverageHint();
      entity.GetContents()->SetCoverageHint(Rect::Intersection(
          element_coverage_hint, clip_coverage_stack_.CurrentClipCoverage()));

      FilterInput::Ref destination_input;
      if (renderer_.UsesAvioCoverage()) {
        auto snapshot = ReadableCoverageSnapshot(
            renderer_,
            render_passes_.back().GetEntityPassTarget()->GetRenderTarget(),
            entity.GetCoverage(), entity.GetTransform().Invert());
        if (!snapshot) {
          rendering_failed_ = true;
          return;
        }
        destination_input = FilterInput::Make(*snapshot);
      } else {
        destination_input =
            FilterInput::Make(input_texture, entity.GetTransform().Invert());
      }
      FilterInput::Vector inputs = {std::move(destination_input),
                                    FilterInput::Make(entity.GetContents())};
      auto contents =
          ColorFilterContents::MakeBlend(entity.GetBlendMode(), inputs);
      entity.SetContents(std::move(contents));
      entity.SetBlendMode(BlendMode::kSrc);
    }
  }

  const auto result = GetCurrentRenderPass();
  if (!result) {
    // Failure to produce a render pass should be explained by specific errors
    // in `InlinePassContext::GetRenderPass()`, so avoid log spam and don't
    // append a validation log here.
    return;
  }

  std::optional<AvioContinuousPrimitive> own_primitive;
  if (continuous_geometry) {
    own_primitive = continuous_geometry->Transform(entity.GetTransform());
    if (!own_primitive) {
      rendering_failed_ = true;
      return;
    }
  }
  result->SetAvioContinuousGeometryPrimitive(std::move(own_primitive));
  result->SetDrawCoverage(entity.GetCoverage());
  RecordCoverageDraw(renderer_, entity, *result);
  if (!entity.Render(renderer_, *result)) {
    rendering_failed_ = true;
  } else {
    render_passes_.back().GetOpaqueCoverage().RecordDraw(
        alpha_blend, opaque_overwrite,
        entity.GetContents()->IsOpaque(entity.GetTransform()));
  }
}

std::shared_ptr<RenderPass> Canvas::GetCurrentRenderPass() {
  auto pass = render_passes_.back().GetInlinePassContext()->GetRenderPass();
  if (!pass) {
    rendering_failed_ = true;
  }
  if (pass) {
    pass->SetAvioContinuousClip(transform_stack_.back().continuous_clip);
    pass->SetAvioSample4Clip(transform_stack_.back().sample4_clip,
                             transform_stack_.back().sample4_clip_complete);
  }
  return pass;
}

void Canvas::SetBackdropData(
    std::unordered_map<int64_t, BackdropData> backdrop_data,
    size_t backdrop_count) {
  backdrop_data_ = std::move(backdrop_data);
  backdrop_count_ = backdrop_count;
}

std::shared_ptr<Texture> Canvas::FlipBackdrop(Point global_pass_position,
                                              bool should_remove_texture,
                                              bool should_use_onscreen,
                                              bool post_depth_increment) {
  LazyRenderingConfig rendering_config = std::move(render_passes_.back());
  const auto previous_opaque = rendering_config.GetOpaqueCoverage();
  render_passes_.pop_back();

  // If the very first thing we render in this EntityPass is a subpass that
  // happens to have a backdrop filter or advanced blend, than that backdrop
  // filter/blend will sample from an uninitialized texture.
  //
  // By calling `pass_context.GetRenderPass` here, we force the texture to pass
  // through at least one RenderPass with the correct clear configuration before
  // any sampling occurs.
  //
  // In cases where there are no contents, we
  // could instead check the clear color and initialize a 1x2 CPU texture
  // instead of ending the pass.
  rendering_config.GetInlinePassContext()->GetRenderPass();
  if (!rendering_config.GetInlinePassContext()->EndPass()) {
    rendering_failed_ = true;
    VALIDATION_LOG
        << "Failed to end the current render pass in order to read from "
           "the backdrop texture and apply an advanced blend or backdrop "
           "filter.";
    // Note: adding this render pass ensures there are no later crashes from
    // unbalanced save layers. Ideally, this method would return false and the
    // renderer could handle that by terminating dispatch.
    render_passes_.emplace_back(std::move(rendering_config));
    return nullptr;
  }

  const std::shared_ptr<Texture>& input_texture =
      rendering_config.GetInlinePassContext()->GetTexture();

  if (!input_texture) {
    rendering_failed_ = true;
    VALIDATION_LOG << "Failed to fetch the color texture in order to "
                      "apply an advanced blend or backdrop filter.";

    // Note: see above.
    render_passes_.emplace_back(std::move(rendering_config));
    return nullptr;
  }

  if (should_use_onscreen) {
    ColorAttachment color0 = render_target_.GetColorAttachment(0);
    // When MSAA is being used, we end up overriding the entire backdrop by
    // drawing the previous pass texture, and so we don't have to clear it and
    // can use kDontCare.
    color0.load_action = color0.resolve_texture != nullptr
                             ? LoadAction::kDontCare
                             : LoadAction::kLoad;
    render_target_.SetColorAttachment(color0, 0);

    auto entity_pass_target = std::make_unique<EntityPassTarget>(
        render_target_,                                                    //
        renderer_.GetDeviceCapabilities().SupportsReadFromResolve(),       //
        renderer_.GetDeviceCapabilities().SupportsImplicitResolvingMSAA()  //
    );
    // The load action was just chosen for this target two statements above,
    // against the backdrop restore that immediately follows.
    render_passes_.push_back(
        LazyRenderingConfig(renderer_, std::move(entity_pass_target),
                            /*honor_declared_load_action=*/true));
    requires_readback_ = false;
  } else {
    render_passes_.emplace_back(std::move(rendering_config));
    // If the current texture is being cached for a BDF we need to ensure we
    // don't recycle it during recording; remove it from the entity pass target.
    if (should_remove_texture) {
      render_passes_.back().GetEntityPassTarget()->RemoveSecondary();
    }
  }
  auto pass = GetCurrentRenderPass();
  if (!pass) {
    return nullptr;
  }
  RenderPass& current_render_pass = *pass;

  // A single-sample pass loads its previous contents in place. Restoring that
  // texture with a draw would sample the attached color texture, an undefined
  // feedback loop. The MSAA pass still needs its resolved backdrop drawn back.
  const ColorAttachment color0 =
      (renderer_.UsesAvioCoverage()
           ? render_passes_.back().GetEntityPassTarget()->GetRenderTarget()
           : current_render_pass.GetRenderTarget())
          .GetColorAttachment(0);
  const bool contents_already_present = color0.texture == input_texture;
  FML_DCHECK(!contents_already_present ||
             color0.load_action == LoadAction::kLoad)
      << "A pass writing to the backdrop texture must load it.";

  if (!contents_already_present) {
    // This copy restores an already composited prefix; applying a fractional
    // clip to it again would dim the same edge twice.
    current_render_pass.SetAvioContinuousClip(nullptr);
    current_render_pass.SetAvioSample4Clip(nullptr, true);
    // Eagerly restore the BDF contents.

    // If the pass context returns a backdrop texture, we need to draw it to the
    // current pass. We do this because it's faster and takes significantly less
    // memory than storing/loading large MSAA textures. Also, it's not possible
    // to blit the non-MSAA resolve texture of the previous pass to MSAA
    // textures (let alone a transient one).
    Rect size_rect = Rect::MakeSize(input_texture->GetSize());
    auto msaa_backdrop_contents = TextureContents::MakeRect(size_rect);
    msaa_backdrop_contents->SetStencilEnabled(false);
    msaa_backdrop_contents->SetLabel("MSAA backdrop");
    msaa_backdrop_contents->SetSourceRect(size_rect);
    msaa_backdrop_contents->SetTexture(input_texture);

    Entity msaa_backdrop_entity;
    msaa_backdrop_entity.SetContents(std::move(msaa_backdrop_contents));
    msaa_backdrop_entity.SetBlendMode(BlendMode::kSrc);
    msaa_backdrop_entity.SetClipDepth(std::numeric_limits<uint32_t>::max());
    if (!msaa_backdrop_entity.Render(renderer_, current_render_pass)) {
      rendering_failed_ = true;
      VALIDATION_LOG << "Failed to render MSAA backdrop entity.";
      return nullptr;
    }
  }
  // This is an explicit copy of the exact completed prefix (or the same
  // owning target loading in place), not evidence inferred from a Load.
  render_passes_.back().GetOpaqueCoverage() = previous_opaque;

  current_render_pass.SetAvioContinuousClip(
      transform_stack_.back().continuous_clip);
  current_render_pass.SetAvioSample4Clip(
      transform_stack_.back().sample4_clip,
      transform_stack_.back().sample4_clip_complete);
  // Restore any clips that were recorded before the backdrop filter was
  // applied.
  auto& replay_entities = clip_coverage_stack_.GetReplayEntities();
  uint64_t current_depth =
      post_depth_increment ? current_depth_ - 1 : current_depth_;
  for (const auto& replay : replay_entities) {
    if (replay.clip_depth <= current_depth) {
      continue;
    }

    SetClipScissor(replay.clip_coverage, current_render_pass,
                   global_pass_position);
    if (!replay.clip_contents.Render(renderer_, current_render_pass,
                                     replay.clip_depth)) {
      rendering_failed_ = true;
      VALIDATION_LOG << "Failed to render entity for clip restore.";
    }
  }

  return input_texture;
}

bool Canvas::SupportsBlitToOnscreen() const {
  return renderer_.GetContext()
             ->GetCapabilities()
             ->SupportsTextureToTextureBlits() &&
         renderer_.GetContext()->GetBackendType() ==
             Context::BackendType::kMetal;
}

bool Canvas::BlitToOnscreen(bool is_onscreen) {
  auto command_buffer = renderer_.GetContext()->CreateCommandBuffer();
  if (!command_buffer) {
    return false;
  }
  command_buffer->SetLabel("EntityPass Root Command Buffer");
  auto offscreen_target = render_passes_.back()
                              .GetInlinePassContext()
                              ->GetPassTarget()
                              .GetRenderTarget();
  if (SupportsBlitToOnscreen()) {
    auto blit_pass = command_buffer->CreateBlitPass();
    if (!blit_pass ||
        !blit_pass->AddCopy(offscreen_target.GetRenderTargetTexture(),
                            render_target_.GetRenderTargetTexture())) {
      return false;
    }
    if (!blit_pass->EncodeCommands()) {
      VALIDATION_LOG << "Failed to encode root pass blit command.";
      return false;
    }
  } else {
    auto render_pass = command_buffer->CreateRenderPass(render_target_);
    if (!render_pass) {
      return false;
    }
    render_pass->SetLabel("EntityPass Root Render Pass");

    {
      auto size_rect = Rect::MakeSize(offscreen_target.GetRenderTargetSize());
      auto contents = TextureContents::MakeRect(size_rect);
      contents->SetTexture(offscreen_target.GetRenderTargetTexture());
      contents->SetSourceRect(size_rect);
      contents->SetLabel("Root pass blit");

      Entity entity;
      entity.SetContents(contents);
      entity.SetBlendMode(BlendMode::kSrc);

      if (!entity.Render(renderer_, *render_pass)) {
        VALIDATION_LOG << "Failed to render EntityPass root blit.";
        return false;
      }
    }

    if (!render_pass->EncodeCommands()) {
      VALIDATION_LOG << "Failed to encode root pass command buffer.";
      return false;
    }
  }

  if (is_onscreen) {
    return renderer_.GetContext()->SubmitOnscreen(std::move(command_buffer));
  } else {
    return renderer_.GetContext()->EnqueueCommandBuffer(
        std::move(command_buffer));
  }
}

bool Canvas::EnsureFinalMipmapGeneration() const {
  if (!render_target_.GetRenderTargetTexture()->NeedsMipmapGeneration()) {
    return true;
  }
  std::shared_ptr<CommandBuffer> cmd_buffer =
      renderer_.GetContext()->CreateCommandBuffer();
  if (!cmd_buffer) {
    return false;
  }
  std::shared_ptr<BlitPass> blit_pass = cmd_buffer->CreateBlitPass();
  if (!blit_pass) {
    return false;
  }
  if (!blit_pass->GenerateMipmap(render_target_.GetRenderTargetTexture()) ||
      !blit_pass->EncodeCommands()) {
    return false;
  }
  return renderer_.GetContext()->EnqueueCommandBuffer(std::move(cmd_buffer));
}

bool Canvas::EndReplay() {
  FML_DCHECK(render_passes_.size() == 1u);
  if (!GetCurrentRenderPass()) {
    rendering_failed_ = true;
  }
  if (!render_passes_.back().GetInlinePassContext()->EndPass(
          /*is_onscreen=*/!requires_readback_ && is_onscreen_)) {
    rendering_failed_ = true;
  }
  backdrop_data_.clear();

  if (!rendering_failed_ && requires_readback_ &&
      !BlitToOnscreen(/*is_onscreen=*/is_onscreen_)) {
    rendering_failed_ = true;
  }
  if (!rendering_failed_ && !EnsureFinalMipmapGeneration()) {
    rendering_failed_ = true;
    VALIDATION_LOG << "Failed to generate onscreen mipmaps.";
  }
  // Earlier passes may already have queued work. Drain it even after a later
  // failure, so it cannot be submitted as part of an unrelated future frame.
  if (!renderer_.GetContext()->FlushCommandBuffers()) {
    rendering_failed_ = true;
    VALIDATION_LOG << "Failed to submit command buffers";
  }
  render_passes_.clear();
  if (render_target_scope_.has_value()) {
    renderer_.GetRenderTargetCache()->EndScope(*render_target_scope_);
    render_target_scope_.reset();
  }
  clip_geometry_.clear();
  if (avio_raster_frame_open_) {
    renderer_.EndAvioRasterFrame();
    avio_raster_frame_open_ = false;
  }

  Reset();
  Initialize(initial_cull_rect_);
  return !rendering_failed_;
}

bool Canvas::SDFFillRectContainsVisibleClip(const UberSDFParameters& params,
                                            const Matrix& transform) const {
  if (!clip_coverage_stack_.HasCoverage()) {
    return false;
  }
  const std::optional<Rect> clip = clip_coverage_stack_.CurrentClipCoverage();
  if (!clip.has_value()) {
    return false;
  }
  return SDFFillRectContainsClip(params, transform, *clip,
                                 GetGlobalPassPosition());
}

bool Canvas::SDFFillRectContainsClip(const UberSDFParameters& params,
                                     const Matrix& transform,
                                     const Rect& clip_coverage,
                                     Point global_pass_position) {
  if (params.type != UberSDFParameters::Type::kRect ||
      params.stroke.has_value() || !transform.IsAligned2D() ||
      clip_coverage.IsEmpty()) {
    return false;
  }
  const Rect device_rect = Rect::MakeLTRB(params.center.x - params.size.x,
                                          params.center.y - params.size.y,
                                          params.center.x + params.size.x,
                                          params.center.y + params.size.y)
                               .TransformBounds(transform);
  // A pixel the clip touches has its center half a pixel inside the clip's
  // pixel-aligned bounds. If those bounds lie inside the rect, that center is
  // at least half a pixel inside the rect, where the SDF's half-pixel fade
  // has ended and the mask is exactly 1. Clip coverage is recorded in global
  // coordinates; accept the rect only if it also contains the coverage as
  // seen from this pass's origin, so the answer never depends on which of the
  // two a nested pass recorded.
  return device_rect.Contains(Rect::RoundOut(clip_coverage)) &&
         device_rect.Contains(
             Rect::RoundOut(clip_coverage.Shift(global_pass_position)));
}

bool Canvas::IsCompatibleWithSDFRendering(const Paint& paint) {
  if (!paint.anti_alias) {
    return false;
  }
  if (paint.mask_blur_descriptor.has_value()) {
    return false;
  }
  switch (paint.blend_mode) {
    // Incompatible blend modes:
    case BlendMode::kClear:
    case BlendMode::kSrc:
    case BlendMode::kSrcIn:
    case BlendMode::kDstIn:
    case BlendMode::kSrcOut:
    case BlendMode::kDstATop:
    case BlendMode::kPlus:
    case BlendMode::kModulate:
      return false;
    // Compatible blend modes:
    case BlendMode::kDst:
    case BlendMode::kSrcOver:
    case BlendMode::kDstOver:
    case BlendMode::kDstOut:
    case BlendMode::kSrcATop:
    case BlendMode::kXor:
    case BlendMode::kScreen:
    case BlendMode::kOverlay:
    case BlendMode::kDarken:
    case BlendMode::kLighten:
    case BlendMode::kColorDodge:
    case BlendMode::kColorBurn:
    case BlendMode::kHardLight:
    case BlendMode::kSoftLight:
    case BlendMode::kDifference:
    case BlendMode::kExclusion:
    case BlendMode::kMultiply:
    case BlendMode::kHue:
    case BlendMode::kSaturation:
    case BlendMode::kColor:
    case BlendMode::kLuminosity:
      return true;
  }
}

LazyRenderingConfig::LazyRenderingConfig(
    ContentContext& renderer,
    std::unique_ptr<EntityPassTarget> p_entity_pass_target,
    bool honor_declared_load_action)
    : entity_pass_target_(std::move(p_entity_pass_target)) {
  inline_pass_context_ = std::make_unique<InlinePassContext>(
      renderer, *entity_pass_target_, honor_declared_load_action);
  const auto& target = entity_pass_target_->GetRenderTarget();
  const auto& color = target.GetColorAttachment(0);
  const auto action =
      honor_declared_load_action ? color.load_action : LoadAction::kClear;
  clear_on_first_pass_ = action == LoadAction::kClear;
  opaque_coverage_.RecordClear(
      action, color.clear_color.alpha,
      Rect::Make(target.GetContentRect().value_or(
          IRect::MakeSize(target.GetRenderTargetSize()))));
}

bool LazyRenderingConfig::IsApplyingClearColor() const {
  return clear_on_first_pass_ &&
         inline_pass_context_->CanUpdateFirstPassClearColor();
}

EntityPassTarget* LazyRenderingConfig::GetEntityPassTarget() const {
  return entity_pass_target_.get();
}

InlinePassContext* LazyRenderingConfig::GetInlinePassContext() const {
  return inline_pass_context_.get();
}

}  // namespace impeller
