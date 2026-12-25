#pragma once

// The canvas a page is rasterized on: the background a Render request asks
// for, and what the renderer keeps of a canvas between pages. Header-only,
// like the engine it is written against.

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>

#include <parse.h>
#include <render.h>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.pb.h"

namespace grpc_qparse {

// Leaves a one-pixel canvas in this thread's pool in place of the last
// one: a renderer hands its canvas to the pool when it is destroyed.
inline void ReleasePooledCanvas() {
  pdflib::render_config config;
  config.scale = 1.0f;
  config.glyph_bbox_cache_capacity = 0;
  pdflib::renderer<pdflib::BLEND2D> release(config);
  pdflib::size_instruction size;
  size.media_bbox = {0.0, 0.0, 1.0, 1.0};
  size.crop_bbox = size.media_bbox;
  release.set_size(size);
}

// The request's background components, each a finite number; NaN or an
// infinity cannot be laid down as a color.
inline grpc::Status CheckBackground(
    const ai::protomolt::parse::pdf::v1::RenderRequest& request) {
  if (!request.has_background()) return grpc::Status::OK;
  const ai::protomolt::parse::pdf::v1::Color& c = request.background();
  for (double v : {c.red(), c.green(), c.blue(), c.alpha()}) {
    if (!std::isfinite(v)) {
      return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT,
                          "background components must be finite numbers");
    }
  }
  return grpc::Status::OK;
}

// The request's background as a fill the rasterizer paints before any page
// item: the page's CropBox, a point wider on every side so no edge pixel is
// left partly covered. Components are clamped to [0, 1]. The canvas starts
// opaque white (blend2d_renderer.h set_size) and the raster carries no
// transparency, so a background with alpha below 1 lands on that white,
// the way a translucent page shows on a white sheet. nullopt when the
// request sets none, which keeps the plain white canvas.
inline std::optional<pdflib::shape_instruction> BackgroundFill(
    const ai::protomolt::parse::pdf::v1::RenderRequest& request,
    const std::array<double, 4>& crop_box) {
  if (!request.has_background()) return std::nullopt;
  const ai::protomolt::parse::pdf::v1::Color& c = request.background();
  auto to_byte = [](double v) {
    return static_cast<int>(std::lround(std::clamp(v, 0.0, 1.0) * 255.0));
  };
  const std::array<int, 3> rgb = {to_byte(c.red()), to_byte(c.green()),
                                  to_byte(c.blue())};
  const double x0 = crop_box[0] - 1.0;
  const double y0 = crop_box[1] - 1.0;
  const double x1 = crop_box[2] + 1.0;
  const double y1 = crop_box[3] + 1.0;
  std::vector<pdflib::shape_subpath> rect;
  rect.emplace_back(
      x0, y0,
      std::vector<pdflib::shape_segment_op>(3, pdflib::SEGMENT_LINE_TO),
      std::vector<double>{x1, x1, x0}, std::vector<double>{y0, y1, y1},
      pdflib::CLOSED, pdflib::RECTANGLE);
  return pdflib::shape_instruction(
      std::move(rect), pdflib::SHAPE_PAINT_FILL, pdflib::SHAPE_FILL_NONZERO,
      /*line_width=*/0.0, /*line_cap=*/0, /*line_join=*/0,
      /*miter_limit=*/10.0, /*dash_array=*/{}, /*dash_phase=*/0.0, rgb, rgb,
      /*stroke_alpha=*/1.0, std::clamp(c.alpha(), 0.0, 1.0));
}

// Hands the page's instructions to the rasterizer, painting the background
// fill, when there is one, right after the canvas is sized and so beneath
// every page item. Duck-typed against
// pdf_render_instructions::iterate_over_instructions.
class BackgroundPainter {
 public:
  BackgroundPainter(pdflib::renderer<pdflib::BLEND2D>& renderer,
                    std::optional<pdflib::shape_instruction> background)
      : renderer_(renderer), background_(std::move(background)) {}

  void set_size(pdflib::size_instruction& instr) {
    renderer_.set_size(instr);
    if (background_.has_value()) renderer_.render_shape(*background_);
  }
  void render_text(pdflib::text_instruction& instr) {
    renderer_.render_text(instr);
  }
  void render_widget(pdflib::text_widget_instruction& instr) {
    renderer_.render_widget(instr);
  }
  void render_bitmap(pdflib::bitmap_instruction& instr) {
    renderer_.render_bitmap(instr);
  }
  void render_shape(pdflib::shape_instruction& instr) {
    renderer_.render_shape(instr);
  }
  void render_shading(pdflib::shading_instruction& instr) {
    renderer_.render_shading(instr);
  }

 private:
  pdflib::renderer<pdflib::BLEND2D>& renderer_;
  std::optional<pdflib::shape_instruction> background_;
};

}  // namespace grpc_qparse
