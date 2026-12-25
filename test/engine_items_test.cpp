// The readers of the engine's items (src/engine_items.h). Each page of the
// fixtures is decoded twice: the way Parse decodes it, read by these readers,
// and with the engine's full pass, written out by the engine itself as JSON.
// Both must say the same of every text cell, shape and image. Cases no
// fixture has are built by hand below.

#include <array>
#include <cmath>
#include <cstdio>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>
#include <qpdf/QPDF.hh>
#include <qpdf/QPDFPageDocumentHelper.hh>

#include "engine_items.h"

namespace pdfv1 = ai::protomolt::parse::pdf::v1;
using grpc_qparse::PageSpaceOffset;
using nlohmann::json;

namespace {

int failures = 0;

void Check(bool ok, const std::string& what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    ++failures;
  }
}

bool Same(double a, double b) { return std::fabs(a - b) < 1e-9; }

const PageSpaceOffset kOffset{-3.0, 5.0};

// The rows of one of the engine's tables, each as column name to value.
std::vector<std::map<std::string, json>> Rows(const json& table) {
  std::vector<std::map<std::string, json>> rows;
  const json& header = table.at("header");
  for (const json& row : table.at("data")) {
    std::map<std::string, json> named;
    for (size_t i = 0; i < header.size(); ++i) {
      named[header[i].get<std::string>()] = row.at(i);
    }
    rows.push_back(std::move(named));
  }
  return rows;
}

template <typename Box>
bool SameBox(const Box& box, const std::map<std::string, json>& row) {
  return Same(box.x0(), row.at("x0").get<double>() + kOffset.dx) &&
         Same(box.y0(), row.at("y0").get<double>() + kOffset.dy) &&
         Same(box.x1(), row.at("x1").get<double>() + kOffset.dx) &&
         Same(box.y1(), row.at("y1").get<double>() + kOffset.dy);
}

bool SameColor(const pdfv1::Color& color, const json& rgb) {
  return Same(color.red(), rgb[0].get<double>() / 255.0) &&
         Same(color.green(), rgb[1].get<double>() / 255.0) &&
         Same(color.blue(), rgb[2].get<double>() / 255.0) &&
         color.alpha() == 1.0;
}

void CheckCells(const pdfv1::PageChunk& chunk, const json& table,
                const std::vector<std::string>& fonts, const std::string& page) {
  std::vector<std::map<std::string, json>> rows;
  for (auto& row : Rows(table)) {
    if (!row.at("widget").get<bool>()) rows.push_back(std::move(row));
  }
  Check(chunk.text_cells_size() == static_cast<int>(rows.size()),
        page + ": " + std::to_string(rows.size()) + " cells, got " +
            std::to_string(chunk.text_cells_size()));
  if (chunk.text_cells_size() != static_cast<int>(rows.size())) return;
  for (int i = 0; i < chunk.text_cells_size(); ++i) {
    const auto& cell = chunk.text_cells(i);
    const auto& row = rows[static_cast<size_t>(i)];
    const std::string what = page + ", cell " + std::to_string(i) + ": ";
    const auto& quad = cell.quad();
    Check(cell.text() == row.at("text").get<std::string>(), what + "text");
    Check(SameBox(cell.bbox(), row), what + "box");
    Check(Same(quad.x0(), row.at("r_x0").get<double>() + kOffset.dx) &&
              Same(quad.y0(), row.at("r_y0").get<double>() + kOffset.dy) &&
              Same(quad.x1(), row.at("r_x1").get<double>() + kOffset.dx) &&
              Same(quad.y1(), row.at("r_y1").get<double>() + kOffset.dy) &&
              Same(quad.x2(), row.at("r_x2").get<double>() + kOffset.dx) &&
              Same(quad.y2(), row.at("r_y2").get<double>() + kOffset.dy) &&
              Same(quad.x3(), row.at("r_x3").get<double>() + kOffset.dx) &&
              Same(quad.y3(), row.at("r_y3").get<double>() + kOffset.dy),
          what + "quad");
    Check((cell.direction() == pdfv1::TEXT_DIRECTION_LEFT_TO_RIGHT) ==
                  row.at("left_to_right").get<bool>() &&
              cell.direction() != pdfv1::TEXT_DIRECTION_UNSPECIFIED,
          what + "direction");
    Check(Same(cell.space_width(), row.at("space-width").get<double>()),
          what + "space width");
    Check(cell.rendering_mode() - 1 == row.at("rendering-mode").get<int>(),
          what + "rendering mode");
    Check(fonts.at(cell.font_id()) == row.at("font-key").get<std::string>() +
                                          "|" +
                                          row.at("font-name").get<std::string>(),
          what + "font");
    Check(cell.font_size() > 0.0, what + "has a font size");
  }
}

void CheckShapes(const pdfv1::PageChunk& chunk, const json& shapes,
                 const std::string& page) {
  Check(chunk.shapes_size() == static_cast<int>(shapes.size()),
        page + ": " + std::to_string(shapes.size()) + " shapes, got " +
            std::to_string(chunk.shapes_size()));
  if (chunk.shapes_size() != static_cast<int>(shapes.size())) return;
  for (int i = 0; i < chunk.shapes_size(); ++i) {
    const auto& shape = chunk.shapes(i);
    const json& want = shapes[static_cast<size_t>(i)];
    const std::string what = page + ", shape " + std::to_string(i) + ": ";
    const size_t points = want.at("x").size();
    const bool closed = want.at("closing-type").get<int>() == 2;
    Check(shape.segments_size() == static_cast<int>(points + (closed ? 1 : 0)),
          what + "number of segments");
    if (shape.segments_size() < static_cast<int>(points)) continue;
    std::array<double, 4> box = {
        std::numeric_limits<double>::max(), std::numeric_limits<double>::max(),
        std::numeric_limits<double>::lowest(),
        std::numeric_limits<double>::lowest()};
    for (size_t p = 0; p < points; ++p) {
      const auto& segment = shape.segments(static_cast<int>(p));
      const double x = want.at("x")[p].get<double>() + kOffset.dx;
      const double y = want.at("y")[p].get<double>() + kOffset.dy;
      Check(p == 0 ? segment.has_move_to() : segment.has_line_to(),
            what + "a move, then lines");
      const auto& point = p == 0 ? segment.move_to() : segment.line_to();
      Check(Same(point.x(), x) && Same(point.y(), y), what + "point");
      box = {std::min(box[0], x), std::min(box[1], y), std::max(box[2], x),
             std::max(box[3], y)};
    }
    Check(!closed || shape.segments(static_cast<int>(points)).close(),
          what + "closed");
    Check(Same(shape.bbox().x0(), box[0]) && Same(shape.bbox().y0(), box[1]) &&
              Same(shape.bbox().x1(), box[2]) && Same(shape.bbox().y1(), box[3]),
          what + "box");
    Check(Same(shape.line_width(), want.at("line-width").get<double>()),
          what + "line width");
    Check(SameColor(shape.fill_color(), want.at("rgb-filling")) &&
              SameColor(shape.stroke_color(), want.at("rgb-stroking")),
          what + "colors");
  }
}

void CheckImages(const pdfv1::PageChunk& chunk, const json& table,
                 const std::string& page) {
  const auto rows = Rows(table);
  Check(chunk.images_size() == static_cast<int>(rows.size()),
        page + ": " + std::to_string(rows.size()) + " images, got " +
            std::to_string(chunk.images_size()));
  if (chunk.images_size() != static_cast<int>(rows.size())) return;
  for (int i = 0; i < chunk.images_size(); ++i) {
    const auto& image = chunk.images(i);
    const auto& row = rows[static_cast<size_t>(i)];
    const std::string what = page + ", image " + std::to_string(i) + ": ";
    Check(SameBox(image.bbox(), row), what + "box");
    Check(image.quad().x2() == image.bbox().x1() &&
              image.quad().y2() == image.bbox().y1() &&
              image.quad().x3() == image.bbox().x0(),
          what + "quad");
    Check(static_cast<int>(image.source_width_px()) ==
                  row.at("image_width").get<int>() &&
              static_cast<int>(image.source_height_px()) ==
                  row.at("image_height").get<int>() &&
              static_cast<int>(image.bits_per_component()) ==
                  row.at("bits_per_component").get<int>(),
          what + "declared size");
    Check(image.resource_name() ==
                  grpc_qparse::BareName(row.at("xobject_key").get<std::string>()) &&
              image.colorspace() ==
                  grpc_qparse::BareName(row.at("color_space").get<std::string>()),
          what + "names");
  }
}

// How much of each kind the fixtures held, so that a run that compared
// nothing does not pass.
struct Compared {
  int cells = 0;
  int shapes = 0;
  int images = 0;
};

void CheckFixture(const std::string& path, Compared* compared) {
  QPDF pdf;
  pdf.setSuppressWarnings(true);
  pdf.processFile(path.c_str());
  int index = 0;
  for (auto& helper : QPDFPageDocumentHelper(pdf).getAllPages()) {
    const std::string page = path + " page " + std::to_string(index);
    pdflib::decode_config full;
    full.page_boundary = "media_box";
    full.extract_bitmap_pixels = false;
    pdflib::pdf_decoder<pdflib::PAGE> written(helper.getObjectHandle(), index);
    written.decode_page(full);
    const json want = written.get(full).at("sanitized");

    pdflib::decode_config lean = full;
    lean.do_sanitization = false;
    lean.keep_char_cells = false;
    pdflib::pdf_decoder<pdflib::PAGE> read(helper.getObjectHandle(), index);
    read.decode_page(lean);
    std::vector<std::string> fonts;
    pdfv1::PageChunk chunk;
    auto cells = grpc_qparse::LineCells(read);
    const uint64_t items = grpc_qparse::FillTextCells(
        cells, kOffset,
        [&fonts](const std::string& key, const std::string& name) {
          fonts.push_back(key + "|" + name);
          return static_cast<uint32_t>(fonts.size() - 1);
        },
        &chunk);
    grpc_qparse::FillShapes(read.get_page_shapes(), kOffset, &chunk);
    grpc_qparse::FillImages(read.get_page_images(), kOffset, &chunk);

    Check(items == static_cast<uint64_t>(chunk.text_cells_size()),
          page + ": the count is that of the cells");
    CheckCells(chunk, want.at("cells"), fonts, page);
    CheckShapes(chunk, want.at("shapes"), page);
    CheckImages(chunk, want.at("images"), page);
    compared->cells += chunk.text_cells_size();
    compared->shapes += chunk.shapes_size();
    compared->images += chunk.images_size();
    ++index;
  }
  Check(index > 0, path + " has a page");
}

uint32_t NoFont(const std::string&, const std::string&) { return 0; }

void CheckBuiltByHand() {
  // A widget's cell is not a text cell, a mode the contract does not have is
  // not carried, and neither is a size that is none.
  {
    pdflib::page_item<pdflib::PAGE_CELLS> cells;
    pdflib::page_item<pdflib::PAGE_CELL> cell;
    cell.x0 = 3000000.25;
    cell.y0 = cell.x1 = cell.y1 = 0.0;
    cell.r_x0 = cell.r_y0 = cell.r_x1 = cell.r_y1 = 0.0;
    cell.r_x2 = cell.r_y2 = cell.r_x3 = cell.r_y3 = 0.0;
    cell.space_width = 0.0;
    cell.widget = false;
    cell.text = "kept";
    cell.rendering_mode = 8;
    cell.left_to_right = false;
    cell.nominal_text_height = std::numeric_limits<double>::infinity();
    cells.push_back(cell);
    cell.nominal_text_height = 0.0;
    cell.rendering_mode = 3;
    cells.push_back(cell);
    cell.widget = true;
    cell.text = "field";
    cells.push_back(cell);
    pdfv1::PageChunk chunk;
    const uint64_t items =
        grpc_qparse::FillTextCells(cells, kOffset, NoFont, &chunk);
    Check(items == 2 && chunk.text_cells_size() == 2,
          "by hand: a widget cell is left out");
    if (chunk.text_cells_size() == 2) {
      Check(Same(chunk.text_cells(0).bbox().x0(), 3000000.25 + kOffset.dx),
            "by hand: a coordinate over two million is itself");
      Check(chunk.text_cells(0).direction() ==
                pdfv1::TEXT_DIRECTION_RIGHT_TO_LEFT,
            "by hand: right to left");
      Check(chunk.text_cells(0).rendering_mode() ==
                    pdfv1::TEXT_RENDERING_MODE_UNSPECIFIED &&
                chunk.text_cells(1).rendering_mode() == 4,
            "by hand: only a mode the contract has is set");
      Check(!chunk.text_cells(0).has_font_size() &&
                !chunk.text_cells(1).has_font_size(),
            "by hand: an infinite or zero size is not carried");
    }
  }
  // A finite number near the end of the range of a double stays finite.
  {
    pdflib::page_item<pdflib::PAGE_CELLS> cells;
    pdflib::page_item<pdflib::PAGE_CELL> cell;
    cell.x0 = cell.y0 = cell.r_x0 = cell.r_y0 = -1e306;
    cell.x1 = cell.y1 = cell.r_x1 = cell.r_y1 = 1e306;
    cell.r_x2 = cell.r_y2 = cell.r_x3 = cell.r_y3 = 0.0;
    cell.space_width = 1e306;
    cell.widget = false;
    cell.text = "huge";
    cell.rendering_mode = 0;
    cell.left_to_right = true;
    cell.nominal_text_height = 1e306;
    cells.push_back(cell);
    pdfv1::PageChunk chunk;
    grpc_qparse::FillTextCells(cells, kOffset, NoFont, &chunk);
    const auto& huge = chunk.text_cells(0);
    Check(huge.font_size() == 1e306 && huge.space_width() == 1e306,
          "by hand: a huge size stays finite");
    Check(huge.bbox().x0() == -1e306 && huge.bbox().y1() == 1e306 &&
              huge.quad().x1() == 1e306,
          "by hand: a huge coordinate stays finite");
  }
  // A shape without a point carries nothing; one whose coordinates do not
  // pair up fails the page.
  {
    pdflib::page_item<pdflib::PAGE_SHAPES> shapes;
    pdflib::page_item<pdflib::PAGE_SHAPE> shape;
    shapes.push_back(shape);
    pdfv1::PageChunk chunk;
    grpc_qparse::FillShapes(shapes, kOffset, &chunk);
    Check(chunk.shapes_size() == 0, "by hand: an empty shape is left out");
    shape.append(1.0, 2.0);
    shape.get_y().push_back(3.0);
    shapes.push_back(shape);
    std::string error;
    try {
      grpc_qparse::FillShapes(shapes, kOffset, &chunk);
    } catch (const std::logic_error& e) {
      error = e.what();
    }
    Check(error.find("1 x and 2 y") != std::string::npos,
          "by hand: coordinates that do not pair up are an error");
  }
  // A negative size or depth and an empty name are not carried.
  {
    pdflib::page_item<pdflib::PAGE_IMAGES> images;
    pdflib::page_item<pdflib::PAGE_IMAGE> image;
    image.image_width = -1;
    image.image_height = 4;
    image.bits_per_component = -8;
    image.image_mask = true;
    images.push_back(image);
    pdfv1::PageChunk chunk;
    grpc_qparse::FillImages(images, kOffset, &chunk);
    Check(chunk.images_size() == 1, "by hand: the image is listed");
    if (chunk.images_size() == 1) {
      const auto& got = chunk.images(0);
      Check(got.source_width_px() == 0 && got.source_height_px() == 4 &&
                !got.has_bits_per_component() && !got.has_colorspace() &&
                !got.has_resource_name(),
            "by hand: what the dictionary has wrong is not carried");
      Check(got.is_mask(), "by hand: a stencil mask says that it is one");
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 3) {
    std::fprintf(stderr, "usage: %s <fixtures dir> <resources dir>\n", argv[0]);
    return 2;
  }
  loguru::g_stderr_verbosity = loguru::Verbosity_ERROR;
  resource_utils::set_resources_dir(argv[2]);
  json data = json::object();
  data[pdflib::pdf_resource<pdflib::PAGE_FONT>::RESOURCE_DIR_KEY] =
      std::string(argv[2]);
  std::unordered_map<std::string, double> timings;
  pdflib::pdf_resource<pdflib::PAGE_FONT>::initialise(data, timings);

  Compared compared;
  for (const char* name :
       {"hello.pdf", "rich.pdf", "fonts.pdf", "frames.pdf", "annots.pdf"}) {
    CheckFixture(std::string(argv[1]) + "/" + name, &compared);
  }
  std::printf("compared %d cells, %d shapes and %d images\n", compared.cells,
              compared.shapes, compared.images);
  Check(compared.cells > 0 && compared.shapes > 0 && compared.images > 0,
        "the fixtures have all three kinds");
  CheckBuiltByHand();

  if (failures == 0) std::printf("engine items test passed\n");
  return failures == 0 ? 0 : 1;
}
