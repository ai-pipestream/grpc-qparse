#ifndef GRPC_QPARSE_ENGINE_ITEMS_H_
#define GRPC_QPARSE_ENGINE_ITEMS_H_

// Reads a decoded page's text cells, shapes and images out of the engine's
// own types into the contract's messages. An engine bump that renames or
// retypes one of these fields does not compile, so none can go missing
// unseen.
//
// Header-only because the engine is: its headers define functions that are
// not inline, so a binary can include them in one source file only, and that
// file includes this one.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <parse.h>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.pb.h"
#include "ai/protomolt/parse/pdf/v1/pdf_backend_types.pb.h"

namespace grpc_qparse {

// The shift that puts a coordinate into the contract frame, unrotated user
// space with the CropBox's lower-left corner at (0, 0). The engine moves
// cells, shapes and images to the origin of its page boundary (the MediaBox,
// see ParseDecodeConfig), so they move by the MediaBox origin less the
// CropBox origin.
struct PageSpaceOffset {
  double dx = 0.0;
  double dy = 0.0;
};

// The font id a cell gets, from the engine's key and name for its font.
using CellFont = std::function<uint32_t(const std::string& font_key,
                                        const std::string& font_name)>;

// Coordinates and sizes go out in thousandths of a point. A number that a
// thousandfold takes out of the range of a double has none to round.
inline double Thousandths(double value) {
  const double scaled = 1000.0 * value;
  return std::isfinite(scaled) ? std::round(scaled) / 1000.0 : value;
}

// A name without its leading slash, so a name read from a qpdf dictionary and
// one read from the engine compare.
inline std::string BareName(const std::string& name) {
  return !name.empty() && name.front() == '/' ? name.substr(1) : name;
}

// The page's characters joined into the cells of its lines. This is the
// engine's own line step (page.h sanitise_contents) without the copies of
// the page's characters, shapes and images it takes beside it; the page's
// characters may be changed by it.
inline pdflib::page_item<pdflib::PAGE_CELLS> LineCells(
    pdflib::pdf_decoder<pdflib::PAGE>& page) {
  pdflib::page_item_sanitator<pdflib::PAGE_CELLS> sanitator;
  return sanitator.create_line_cells(page.get_page_cells(),
                                     pdflib::decode_config());
}

// Appends the line cells to chunk as text cells and returns how many. Widget
// cells are left out: they re-enter through the form-field family. A cell
// has the font and the font size of its first character. The size is the one
// the text is drawn at, after the text matrix and every transformation
// around it, because many producers set `1 Tf` and scale with the matrix.
inline uint64_t FillTextCells(
    pdflib::page_item<pdflib::PAGE_CELLS>& cells, const PageSpaceOffset& offset,
    const CellFont& font, ai::protomolt::parse::pdf::v1::PageChunk* chunk) {
  namespace pdfv1 = ai::protomolt::parse::pdf::v1;
  uint64_t items = 0;
  const auto x = [&offset](double v) { return Thousandths(v) + offset.dx; };
  const auto y = [&offset](double v) { return Thousandths(v) + offset.dy; };
  for (const auto& item : cells) {
    if (item.widget) continue;
    auto* cell = chunk->add_text_cells();
    cell->set_text(item.text);
    auto* bbox = cell->mutable_bbox();
    bbox->set_x0(x(item.x0));
    bbox->set_y0(y(item.y0));
    bbox->set_x1(x(item.x1));
    bbox->set_y1(y(item.y1));
    auto* quad = cell->mutable_quad();
    quad->set_x0(x(item.r_x0));
    quad->set_y0(y(item.r_y0));
    quad->set_x1(x(item.r_x1));
    quad->set_y1(y(item.r_y1));
    quad->set_x2(x(item.r_x2));
    quad->set_y2(y(item.r_y2));
    quad->set_x3(x(item.r_x3));
    quad->set_y3(y(item.r_y3));
    cell->set_direction(item.left_to_right
                            ? pdfv1::TEXT_DIRECTION_LEFT_TO_RIGHT
                            : pdfv1::TEXT_DIRECTION_RIGHT_TO_LEFT);
    cell->set_space_width(Thousandths(item.space_width));
    if (item.rendering_mode >= 0 && item.rendering_mode <= 7) {
      cell->set_rendering_mode(
          static_cast<pdfv1::TextRenderingMode>(item.rendering_mode + 1));
    }
    if (item.nominal_text_height > 0.0 &&
        std::isfinite(item.nominal_text_height)) {
      cell->set_font_size(Thousandths(item.nominal_text_height));
    }
    cell->set_font_id(font(item.font_key, item.font_name));
    ++items;
  }
  return items;
}

// Appends the shapes to chunk as vector shapes. A shape with no point has
// nothing to carry.
inline void FillShapes(pdflib::page_item<pdflib::PAGE_SHAPES>& shapes,
                       const PageSpaceOffset& offset,
                       ai::protomolt::parse::pdf::v1::PageChunk* chunk) {
  namespace pdfv1 = ai::protomolt::parse::pdf::v1;
  for (const auto& item : shapes) {
    const std::vector<double>& xs = item.get_x();
    const std::vector<double>& ys = item.get_y();
    if (xs.size() != ys.size()) {
      throw std::logic_error("a shape of the engine has " +
                             std::to_string(xs.size()) + " x and " +
                             std::to_string(ys.size()) + " y coordinates");
    }
    if (xs.empty()) continue;
    auto* shape = chunk->add_shapes();
    double min_x = Thousandths(xs[0]) + offset.dx;
    double min_y = Thousandths(ys[0]) + offset.dy;
    double max_x = min_x;
    double max_y = min_y;
    for (size_t i = 0; i < xs.size(); ++i) {
      const double x = Thousandths(xs[i]) + offset.dx;
      const double y = Thousandths(ys[i]) + offset.dy;
      min_x = std::min(min_x, x);
      min_y = std::min(min_y, y);
      max_x = std::max(max_x, x);
      max_y = std::max(max_y, y);
      auto* seg = shape->add_segments();
      pdfv1::PathPoint* point =
          i == 0 ? seg->mutable_move_to() : seg->mutable_line_to();
      point->set_x(x);
      point->set_y(y);
    }
    if (item.get_closing_type() == pdflib::CLOSED) {
      shape->add_segments()->set_close(true);
    }
    auto* box = shape->mutable_bbox();
    box->set_x0(min_x);
    box->set_y0(min_y);
    box->set_x1(max_x);
    box->set_y1(max_y);
    shape->set_line_width(Thousandths(item.get_line_width()));
    const auto fill_color = [](const std::array<int, 3>& rgb,
                               pdfv1::Color* color) {
      color->set_red(rgb[0] / 255.0);
      color->set_green(rgb[1] / 255.0);
      color->set_blue(rgb[2] / 255.0);
      color->set_alpha(1.0);
    };
    fill_color(item.get_rgb_filling_ops(), shape->mutable_fill_color());
    fill_color(item.get_rgb_stroking_ops(), shape->mutable_stroke_color());
  }
}

// Appends the images to chunk as placed images. A negative size or depth,
// which the engine passes on from a broken dictionary, is not carried.
inline void FillImages(pdflib::page_item<pdflib::PAGE_IMAGES>& images,
                       const PageSpaceOffset& offset,
                       ai::protomolt::parse::pdf::v1::PageChunk* chunk) {
  for (const auto& item : images) {
    auto* image = chunk->add_images();
    auto* bbox = image->mutable_bbox();
    bbox->set_x0(item.x0 + offset.dx);
    bbox->set_y0(item.y0 + offset.dy);
    bbox->set_x1(item.x1 + offset.dx);
    bbox->set_y1(item.y1 + offset.dy);
    auto* quad = image->mutable_quad();
    quad->set_x0(bbox->x0());
    quad->set_y0(bbox->y0());
    quad->set_x1(bbox->x1());
    quad->set_y1(bbox->y0());
    quad->set_x2(bbox->x1());
    quad->set_y2(bbox->y1());
    quad->set_x3(bbox->x0());
    quad->set_y3(bbox->y1());
    if (item.image_width >= 0) {
      image->set_source_width_px(static_cast<uint32_t>(item.image_width));
    }
    if (item.image_height >= 0) {
      image->set_source_height_px(static_cast<uint32_t>(item.image_height));
    }
    if (item.bits_per_component >= 0) {
      image->set_bits_per_component(
          static_cast<uint32_t>(item.bits_per_component));
    }
    image->set_is_mask(item.image_mask);
    if (std::string space = BareName(item.color_space); !space.empty()) {
      image->set_colorspace(std::move(space));
    }
    if (std::string key = BareName(item.xobject_key); !key.empty()) {
      image->set_resource_name(std::move(key));
    }
  }
}

}  // namespace grpc_qparse

#endif  // GRPC_QPARSE_ENGINE_ITEMS_H_
