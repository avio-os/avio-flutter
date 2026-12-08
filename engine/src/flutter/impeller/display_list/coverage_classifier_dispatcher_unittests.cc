// Copyright 2013 The Flutter Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "flutter/display_list/dl_builder.h"
#include "flutter/display_list/effects/dl_color_source.h"
#include "flutter/display_list/effects/dl_mask_filter.h"
#include "flutter/testing/testing.h"
#include "gtest/gtest.h"
#include "impeller/display_list/canvas.h"
#include "impeller/display_list/coverage_classifier.h"
#include "impeller/display_list/dl_text_impeller.h"
#include "impeller/display_list/legacy_analytic_source.h"
#include "impeller/typographer/backends/skia/text_frame_skia.h"
#include "third_party/skia/include/core/SkFont.h"
#include "txt/platform.h"

namespace impeller {
namespace {
TEST(CoverageDisplayListPrepass, RecordedOperationsReachScopeAndClipAnalysis) {
  flutter::DisplayListBuilder builder;
  builder.ClipRect(Rect::MakeLTRB(.25f, .25f, 99.75f, 99.75f),
                   flutter::DlClipOp::kIntersect, true);
  builder.Save();
  builder.Translate(10, 20);
  flutter::DlPaint paint;
  paint.setDrawStyle(flutter::DlDrawStyle::kStroke);
  paint.setStrokeWidth(2);
  builder.DrawArc(Rect::MakeLTRB(0, 0, 20, 10), 0, 90, false, paint);
  builder.Restore();
  const auto blur =
      flutter::DlImageFilter::MakeBlur(2, 2, flutter::DlTileMode::kClamp);
  builder.SaveLayer(Rect::MakeLTRB(0, 0, 30, 30), nullptr, blur.get());
  builder.DrawRect(Rect::MakeLTRB(0, 0, 30, 30), paint);
  builder.Restore();
  auto storage = std::make_shared<CoverageDisplayListPlan>(Rect{}, 4);
  auto plan = ClassifyCoverageDisplayList(builder.Build(), storage,
                                          Rect::MakeLTRB(0, 0, 100, 100), 4);
  ASSERT_TRUE(plan);
  ASSERT_EQ(plan->GetScopes().size(), 2u);
  ASSERT_EQ(plan->GetClips().size(), 1u);
  EXPECT_EQ(plan->GetClips()[0].GetStrategy(),
            ClipCoverageStrategy::kDestinationReadBarrier);
  EXPECT_EQ(
      plan->GetReasons()[static_cast<size_t>(AvioCoverageReason::kClassArc)]
          .draw_count,
      1u);
  EXPECT_GT(plan->GetPeakLayerBytes(),
            plan->GetScopes()[1].nominal_layer_bytes);
  EXPECT_FALSE(plan->GetRoot().can_render_direct_1x);
}
TEST(CoverageDisplayListPrepass,
     RetainedPlanCannotBeOverwrittenByNestedReplay) {
  flutter::DisplayListBuilder builder;
  builder.DrawRect(Rect::MakeLTRB(1, 2, 3, 4), flutter::DlPaint{});
  auto list = builder.Build();
  auto storage = std::make_shared<CoverageDisplayListPlan>(Rect{}, 4);
  auto first = ClassifyCoverageDisplayList(list, storage,
                                           Rect::MakeLTRB(0, 0, 100, 100), 4);
  ASSERT_TRUE(first);
  const auto count = first->GetRoot().draw_count;
  EXPECT_FALSE(ClassifyCoverageDisplayList(list, storage,
                                           Rect::MakeLTRB(0, 0, 10, 10), 4));
  EXPECT_EQ(first->GetRoot().draw_count, count);
  first.reset();
  EXPECT_TRUE(ClassifyCoverageDisplayList(list, storage,
                                          Rect::MakeLTRB(0, 0, 10, 10), 4));
}
TEST(CoverageDisplayListPrepass, SdfEligibilityUsesActualOwnerAndDrawKinds) {
  flutter::DisplayListBuilder builder;
  const flutter::DlPaint paint;
  builder.Rotate(15);
  builder.DrawRect(Rect::MakeLTRB(2, 3, 40, 50), paint);
  builder.DrawOval(Rect::MakeLTRB(30, 40, 90, 95), paint);
  builder.DrawCircle({10, 20}, 4, paint);
  builder.DrawRoundRect(
      flutter::DlRoundRect::MakeRectRadius(Rect::MakeWH(40, 40), 6), paint);
  builder.DrawRoundSuperellipse(
      flutter::DlRoundSuperellipse::MakeRectRadius(Rect::MakeWH(40, 40), 6),
      paint);
  auto list = builder.Build();
  auto storage = std::make_shared<CoverageDisplayListPlan>(Rect{}, 4);
  auto plan = ClassifyCoverageDisplayList(
      list, storage, Rect::MakeLTRB(0, 0, 100, 100), 4, true);
  ASSERT_TRUE(plan);
  EXPECT_TRUE(plan->GetRoot().can_render_direct_1x);
  EXPECT_TRUE(plan->GetRoot().requires_legacy_sdf);
  EXPECT_EQ(plan->GetRoot().draw_count, 5u);
  plan.reset();
  plan = ClassifyCoverageDisplayList(list, storage,
                                     Rect::MakeLTRB(0, 0, 100, 100), 4, false);
  ASSERT_TRUE(plan);
  EXPECT_FALSE(plan->GetRoot().can_render_direct_1x);
  EXPECT_FALSE(plan->GetRoot().requires_legacy_sdf);
}

TEST(CoverageDisplayListPrepass, AsymmetricRseNeverClaimsUniformUberSdfScope) {
  flutter::DisplayListBuilder builder;
  builder.DrawRoundSuperellipse(
      flutter::DlRoundSuperellipse::MakeRectRadii(
          Rect::MakeWH(40, 40), RoundingRadii{.top_left = Size(5, 5),
                                              .top_right = Size(6, 6),
                                              .bottom_left = Size(7, 7),
                                              .bottom_right = Size(8, 8)}),
      flutter::DlPaint{});
  auto storage = std::make_shared<CoverageDisplayListPlan>(Rect{}, 4);
  auto plan = ClassifyCoverageDisplayList(builder.Build(), storage,
                                          Rect::MakeWH(100, 100), 4, true);
  ASSERT_TRUE(plan);
  EXPECT_FALSE(plan->GetRoot().can_render_direct_1x);
  EXPECT_FALSE(plan->GetRoot().requires_legacy_sdf);
}
TEST(CoverageDisplayListPrepass, MixedNativeGeometryNeverClaimsSdfOnlyPass) {
  flutter::DisplayListBuilder builder;
  const flutter::DlPaint paint;
  builder.DrawRect(Rect::MakeLTRB(2, 3, 40, 50), paint);
  builder.DrawArc(Rect::MakeLTRB(5, 6, 60, 70), 0, 90, false, paint);
  auto storage = std::make_shared<CoverageDisplayListPlan>(Rect{}, 4);
  const auto plan = ClassifyCoverageDisplayList(
      builder.Build(), storage, Rect::MakeLTRB(0, 0, 100, 100), 4, true);
  ASSERT_TRUE(plan);
  EXPECT_FALSE(plan->GetRoot().can_render_direct_1x);
  EXPECT_TRUE(plan->GetRoot().requires_legacy_sdf);
}

TEST(CoverageDisplayListPrepass, SdfCandidateOutsideClipUsesNativeFringeFacts) {
  const Rect bounds = Rect::MakeLTRB(0, 0, 100, 100);
  const Rect fringe = Rect::MakeLTRB(10.25f, 10.25f, 89.75f, 89.75f);
  for (const bool before_clip : {true, false}) {
    flutter::DisplayListBuilder builder;
    const flutter::DlPaint paint;
    if (before_clip) {
      builder.DrawRect(fringe, paint);
    }
    builder.Save();
    builder.ClipRect(fringe, flutter::DlClipOp::kIntersect, true);
    builder.DrawRect(bounds, paint);
    builder.Restore();
    if (!before_clip) {
      builder.DrawRect(fringe, paint);
    }
    auto storage = std::make_shared<CoverageDisplayListPlan>(Rect{}, 4);
    const auto plan =
        ClassifyCoverageDisplayList(builder.Build(), storage, bounds, 4, true);
    ASSERT_TRUE(plan);
    ASSERT_EQ(plan->GetClips().size(), 1u);
    // Actual Canvas selection is native4 for this clipped root. Keeping an
    // analytic source does not certify the complete sample/clip correlation.
    EXPECT_TRUE(plan->GetRoot().requires_legacy_sdf);
    EXPECT_FALSE(plan->GetRoot().can_render_direct_1x);
    EXPECT_FALSE(plan->GetClips()[0].no_external_fringe_correlation);
  }
}

TEST(CoverageDisplayListPrepass, ShellTextAndClipRetainNativeAnalyticSource) {
  auto data = flutter::testing::OpenFixtureAsSkData("Roboto-Regular.ttf");
  ASSERT_TRUE(data);
  auto manager = txt::GetDefaultFontManager();
  ASSERT_TRUE(manager);
  auto typeface = manager->makeFromData(data);
  ASSERT_TRUE(typeface);
  auto blob = SkTextBlob::MakeFromString("Settings", SkFont(typeface, 14));
  ASSERT_TRUE(blob);
  auto frame = MakeTextFrameFromTextBlobSkia(blob);
  ASSERT_TRUE(frame);
  ASSERT_FALSE(frame->GetBounds().IsEmpty());

  flutter::DisplayListBuilder builder;
  const flutter::DlPaint paint;
  builder.DrawRoundRect(flutter::DlRoundRect::MakeRectRadius(
                            Rect::MakeLTRB(4.25, 4.25, 195.75, 75.75), 8),
                        paint);
  builder.DrawText(flutter::DlTextImpeller::Make(frame), 20, 40, paint);
  builder.Save();
  builder.ClipRect(Rect::MakeLTRB(10.25, 10.25, 189.75, 69.75),
                   flutter::DlClipOp::kIntersect, true);
  builder.DrawCircle({175, 40}, 6, paint);
  builder.Restore();
  auto storage = std::make_shared<CoverageDisplayListPlan>(Rect{}, 4);
  const auto plan = ClassifyCoverageDisplayList(builder.Build(), storage,
                                                Rect::MakeWH(200, 80), 4, true);
  ASSERT_TRUE(plan);
  ASSERT_EQ(plan->GetRoot().draw_count, 3u);
  ASSERT_EQ(plan->GetClips().size(), 1u);
  EXPECT_FALSE(plan->GetRoot().can_render_direct_1x);
  EXPECT_TRUE(plan->GetRoot().requires_legacy_sdf);
  AvioAntialiasingConfig config;
  config.policy = AvioAntialiasingPolicy::kCoverage;
  EXPECT_EQ(SelectLegacyAnalyticSourceRoute(
                config, true, Canvas::IsCompatibleWithSDFRendering(Paint{}),
                plan->GetRoot().can_render_direct_1x),
            LegacyAnalyticSourceRoute::kCoverageNative4);
}

TEST(CoverageDisplayListPrepass,
     En50GradientAndStrokeKeepNativeAnalyticSource) {
  const Rect bounds = Rect::MakeWH(100, 100);
  flutter::DisplayListBuilder builder;
  const flutter::DlColor colors[] = {flutter::DlColor::kWhite(),
                                     flutter::DlColor::kBlack()};
  const float stops[] = {0, 1};
  flutter::DlPaint gradient;
  gradient.setColorSource(flutter::DlColorSource::MakeLinear(
      {0, 0}, {100, 100}, 2, colors, stops, flutter::DlTileMode::kClamp));
  builder.DrawRoundRect(flutter::DlRoundRect::MakeRectRadius(bounds, 8),
                        gradient);
  flutter::DlPaint stroke;
  stroke.setDrawStyle(flutter::DlDrawStyle::kStroke);
  stroke.setStrokeWidth(1.4);
  builder.DrawRoundRect(
      flutter::DlRoundRect::MakeRectRadius(Rect::MakeLTRB(20, 20, 80, 70), 2),
      stroke);
  builder.DrawLine({40, 80}, {60, 80}, stroke);
  auto storage = std::make_shared<CoverageDisplayListPlan>(Rect{}, 4);
  const auto plan =
      ClassifyCoverageDisplayList(builder.Build(), storage, bounds, 4, true);
  ASSERT_TRUE(plan);
  EXPECT_EQ(plan->GetRoot().draw_count, 3u);
  EXPECT_FALSE(plan->GetRoot().can_render_direct_1x);
  AvioAntialiasingConfig config;
  config.policy = AvioAntialiasingPolicy::kCoverage;
  EXPECT_EQ(SelectLegacyAnalyticSourceRoute(
                config, true, Canvas::IsCompatibleWithSDFRendering(Paint{}),
                plan->GetRoot().can_render_direct_1x),
            LegacyAnalyticSourceRoute::kCoverageNative4);
}

TEST(CoverageDisplayListPrepass,
     IntegralClipRectWithFractionalSdfRRectStaysDirect1x) {
  const Rect bounds = Rect::MakeWH(160, 128);
  flutter::DisplayListBuilder builder;
  flutter::DlPaint background;
  background.setColor(flutter::DlColor(0xFF142030u));
  builder.DrawRect(flutter::DlRect::MakeXYWH(0.0f, 0.0f, 160.0f, 128.0f),
                   background);
  builder.Save();
  builder.ClipRect(flutter::DlRect::MakeXYWH(16.0f, 16.0f, 112.0f, 80.0f),
                   flutter::DlClipOp::kIntersect, true);
  flutter::DlPaint card;
  card.setColor(flutter::DlColor(0xFFE6C86Eu));
  card.setAntiAlias(true);
  builder.DrawRoundRect(
      flutter::DlRoundRect::MakeRectRadius(
          flutter::DlRect::MakeXYWH(24.375f, 22.625f, 118.5f, 84.25f), 14.5f),
      card);
  builder.Restore();
  flutter::DlPaint accent;
  accent.setColor(flutter::DlColor(0xFF5FA8E8u));
  accent.setAntiAlias(true);
  builder.DrawRoundRect(
      flutter::DlRoundRect::MakeRectRadius(
          flutter::DlRect::MakeXYWH(10.25f, 102.75f, 44.5f, 18.5f), 5.25f),
      accent);
  auto storage = std::make_shared<CoverageDisplayListPlan>(Rect{}, 4);
  const auto plan =
      ClassifyCoverageDisplayList(builder.Build(), storage, bounds, 4, true);
  ASSERT_TRUE(plan);
  EXPECT_TRUE(plan->GetRoot().can_render_direct_1x);
  EXPECT_TRUE(plan->GetRoot().requires_legacy_sdf);
}

TEST(CoverageDisplayListPrepass,
     BlurMaskFilterBoundsStayTightInsteadOfPoisoningWholeViewport) {
  const Rect viewport = Rect::MakeWH(1600, 96);
  flutter::DisplayListBuilder builder;
  flutter::DlPaint shadow_paint;
  shadow_paint.setColor(flutter::DlColor(0x38080E18u));
  shadow_paint.setMaskFilter(
      flutter::DlBlurMaskFilter::Make(flutter::DlBlurStyle::kNormal, 5.0f));
  // Small shadow on the left side of the viewport: expanded bounds reach
  // [5, 5]..[75, 75], well clear of the right half.
  builder.DrawRoundRect(
      flutter::DlRoundRect::MakeRectRadius(Rect::MakeXYWH(20, 20, 40, 40), 8),
      shadow_paint);

  auto storage = std::make_shared<CoverageDisplayListPlan>(Rect{}, 4);
  const auto plan =
      ClassifyCoverageDisplayList(builder.Build(), storage, viewport, 4, true);
  ASSERT_TRUE(plan);
  // Tight 70x70 blurred bounds (4900 px) must not inflate to full 1600x96
  // (153600 px) viewport pixel area or 3x full-viewport peak layer demand.
  const auto& rejected =
      plan->GetReasons()[static_cast<size_t>(
          AvioCoverageReason::kClassRejectedSource)];
  EXPECT_EQ(rejected.draw_count, 1u);
  EXPECT_LT(rejected.pixel_area, 10000u);
  EXPECT_LT(plan->GetPeakLayerBytes(), 200u * 1024u);
}

TEST(CoverageDisplayListPrepass,
     BlurMaskFilterRespectCtmFalseUsesPhysicalPadding) {
  const Rect viewport = Rect::MakeWH(800, 400);
  flutter::DisplayListBuilder builder;
  builder.Scale(2.0f, 2.0f);
  flutter::DlPaint shadow_paint;
  shadow_paint.setColor(flutter::DlColor(0x80000000u));
  shadow_paint.setMaskFilter(flutter::DlBlurMaskFilter::Make(
      flutter::DlBlurStyle::kNormal, 4.0f, /*respect_ctm=*/false));
  builder.DrawRect(Rect::MakeXYWH(10, 10, 20, 20), shadow_paint);

  auto storage = std::make_shared<CoverageDisplayListPlan>(Rect{}, 4);
  const auto plan =
      ClassifyCoverageDisplayList(builder.Build(), storage, viewport, 4, true);
  ASSERT_TRUE(plan);
  // Physical rect is 40x40 expanded by 3*4 = 12 px on each side -> 64x64 = 4096.
  const auto& rejected =
      plan->GetReasons()[static_cast<size_t>(
          AvioCoverageReason::kClassRejectedSource)];
  EXPECT_EQ(rejected.draw_count, 1u);
  EXPECT_LE(rejected.pixel_area, 64u * 64u);
}

TEST(CoverageDisplayListPrepass,
     BlurMaskFilterInnerStyleAndImageFilterComposeTightly) {
  const Rect viewport = Rect::MakeWH(1600, 400);
  flutter::DisplayListBuilder builder;
  flutter::DlPaint paint;
  paint.setColor(flutter::DlColor(0x80000000u));
  // kInner mask filter + local image filter with respectCTM=true should stay
  // tightly bounded rather than expanding to the full viewport.
  paint.setMaskFilter(flutter::DlBlurMaskFilter::Make(
      flutter::DlBlurStyle::kInner, 4.0f, /*respect_ctm=*/true));
  paint.setImageFilter(flutter::DlImageFilter::MakeBlur(
      2.0f, 2.0f, flutter::DlTileMode::kDecal));
  builder.DrawRect(Rect::MakeXYWH(50, 50, 40, 40), paint);

  auto storage = std::make_shared<CoverageDisplayListPlan>(Rect{}, 4);
  const auto plan =
      ClassifyCoverageDisplayList(builder.Build(), storage, viewport, 4, true);
  ASSERT_TRUE(plan);
  const auto& rejected =
      plan->GetReasons()[static_cast<size_t>(
          AvioCoverageReason::kClassRejectedSource)];
  EXPECT_EQ(rejected.draw_count, 1u);
  EXPECT_LT(rejected.pixel_area, 20000u);
  EXPECT_LT(plan->GetPeakLayerBytes(), 200u * 1024u);
}

TEST(CoverageDisplayListPrepass,
     BlurMaskFilterRespectCtmFalseNonFiniteMatrixClampsToViewport) {
  const Rect viewport = Rect::MakeWH(320, 200);
  flutter::DisplayListBuilder builder;
  builder.Scale(std::numeric_limits<float>::infinity(), 1.0f);
  flutter::DlPaint paint;
  paint.setColor(flutter::DlColor(0x80000000u));
  paint.setMaskFilter(flutter::DlBlurMaskFilter::Make(
      flutter::DlBlurStyle::kNormal, 10.0f, /*respect_ctm=*/false));
  builder.DrawRect(Rect::MakeXYWH(10, 10, 20, 20), paint);

  auto storage = std::make_shared<CoverageDisplayListPlan>(Rect{}, 4);
  const auto plan =
      ClassifyCoverageDisplayList(builder.Build(), storage, viewport, 4, true);
  ASSERT_TRUE(plan);
  const auto& rejected =
      plan->GetReasons()[static_cast<size_t>(
          AvioCoverageReason::kClassRejectedSource)];
  EXPECT_EQ(rejected.draw_count, 1u);
  EXPECT_LE(rejected.pixel_area, 320u * 200u);
}
}  // namespace
}  // namespace impeller
