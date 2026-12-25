// Two things the service reads for itself rather than from the engine: what
// the font table says of a font (its dictionary's /Subtype and descriptor),
// and where a document's %PDF- header may start. Each PDF is written here, so
// the expected values stand beside the dictionaries they come from.

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.h"
#include "qparse_service_impl.h"

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

namespace {

int failures = 0;

void Check(bool ok, const std::string& what) {
  if (!ok) {
    std::fprintf(stderr, "FAIL: %s\n", what.c_str());
    ++failures;
  }
}

std::string ReadFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream buffer;
  buffer << in.rdbuf();
  return buffer.str();
}

std::string Stream(const std::string& data) {
  return "<< /Length " + std::to_string(data.size()) + " >>\nstream\n" + data +
         "\nendstream";
}

// The PDF of these objects, numbered from 1, the catalog.
std::string Pdf(const std::vector<std::string>& objects) {
  std::string out = "%PDF-1.7\n";
  std::string xref = "0000000000 65535 f \n";
  for (std::size_t i = 0; i < objects.size(); ++i) {
    char entry[21];
    std::snprintf(entry, sizeof(entry), "%010zu 00000 n \n", out.size());
    xref += entry;
    out += std::to_string(i + 1) + " 0 obj\n" + objects[i] + "\nendobj\n";
  }
  const std::string size = std::to_string(objects.size() + 1);
  const std::string start = std::to_string(out.size());
  return out + "xref\n0 " + size + "\n" + xref + "trailer\n<< /Size " + size +
         " /Root 1 0 R >>\nstartxref\n" + start + "\n%%EOF\n";
}

// A one-page PDF that draws one line in /F1. Object 5 is the font; its other
// objects follow from 6.
std::string FontPdf(const std::vector<std::string>& font_objects) {
  std::vector<std::string> objects = {
      "<< /Type /Catalog /Pages 2 0 R >>",
      "<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 612 792] >>",
      "<< /Type /Page /Parent 2 0 R /Contents 4 0 R "
      "/Resources << /Font << /F1 5 0 R >> >> >>",
      Stream("BT /F1 18 Tf 72 700 Td (AB) Tj ET"),
  };
  objects.insert(objects.end(), font_objects.begin(), font_objects.end());
  return Pdf(objects);
}

struct ParseResult {
  grpc::Status status;
  pdfv1::LoadStatus load_status = pdfv1::LOAD_STATUS_UNSPECIFIED;
  std::vector<pdfv1::FontRef> fonts;
  std::vector<uint32_t> cell_fonts;  // Each cell's font_id, in order.
  std::vector<double> cell_sizes;    // Each cell's font_size, 0 when unset.
  uint64_t font_count = 0;
  std::string pages;  // The page inventory and every page chunk, serialized.
  int cells = 0;
  pdfv1::DocMeta doc_meta;
  std::vector<std::string> warnings;
};

ParseResult Parse(pdfv1::PdfBackendService::Stub* stub, const std::string& pdf,
                  const std::vector<pdfv1::PdfFamily>& families) {
  grpc::ClientContext ctx;
  ctx.set_deadline(std::chrono::system_clock::now() + std::chrono::seconds(30));
  pdfv1::ParseRequest request;
  request.mutable_document()->set_data(pdf);
  for (pdfv1::PdfFamily family : families) request.add_families(family);
  ParseResult result;
  auto reader = stub->Parse(&ctx, request);
  pdfv1::ParseResponse message;
  while (reader->Read(&message)) {
    if (message.has_header()) {
      result.load_status = message.header().capabilities().load_status();
      for (const auto& page : message.header().pages()) {
        result.pages += page.SerializeAsString();
      }
    } else if (message.has_page()) {
      result.pages += message.page().SerializeAsString();
      result.cells += message.page().text_cells_size();
      for (const auto& cell : message.page().text_cells()) {
        result.cell_fonts.push_back(cell.font_id());
        result.cell_sizes.push_back(cell.font_size());
      }
    } else if (message.has_fonts()) {
      for (const auto& font : message.fonts().fonts()) {
        result.fonts.push_back(font);
      }
    } else if (message.has_doc_meta()) {
      result.doc_meta = message.doc_meta();
    } else if (message.has_trailer()) {
      for (const auto& warning : message.trailer().warnings()) {
        result.warnings.push_back(warning.message());
      }
      for (const auto& entry : message.trailer().counts()) {
        if (entry.family() == pdfv1::PDF_FAMILY_FONTS) {
          result.font_count = entry.count();
        }
      }
    }
  }
  result.status = reader->Finish();
  if (result.status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED) {
    // The handler may never return, and the server would wait for it.
    std::fprintf(stderr, "FAIL: a Parse did not end in 30 s\n");
    std::_Exit(1);
  }
  return result;
}

struct FontCase {
  std::string name;
  std::vector<std::string> objects;
  pdfv1::FontKind kind;
  std::optional<uint32_t> flags;
  std::optional<std::string> family;
};

void CheckFont(const pdfv1::FontRef& font, const FontCase& expected) {
  Check(font.kind() == expected.kind,
        expected.name + ": kind is " + pdfv1::FontKind_Name(expected.kind) +
            ", got " + pdfv1::FontKind_Name(font.kind()));
  Check(font.has_descriptor_flags() == expected.flags.has_value() &&
            font.descriptor_flags() == expected.flags.value_or(0),
        expected.name + ": descriptor_flags");
  Check(font.has_family() == expected.family.has_value() &&
            font.family() == expected.family.value_or(""),
        expected.name + ": family, got \"" + font.family() + "\"");
}

const std::string kSimple =
    " /FirstChar 65 /LastChar 66 /Widths [600 600] "
    "/Encoding /WinAnsiEncoding";

std::string Descriptor(const std::string& entries) {
  return "<< /Type /FontDescriptor /FontName /ABCDEF+Demo-Bd "
         "/FontBBox [-200 -300 1200 1000] /ItalicAngle 0 /Ascent 900 "
         "/Descent -250 /CapHeight 700 /StemV 80 " +
         entries + " >>";
}

std::string SimpleFont(const std::string& subtype) {
  return "<< /Type /Font /Subtype /" + subtype +
         " /BaseFont /ABCDEF+Demo-Bd /FontDescriptor 6 0 R" + kSimple + " >>";
}

// A Type0 font with the given entries of its own, its descendant's
// descriptor, the descendant and a /ToUnicode map.
std::vector<std::string> Type0Font(const std::string& own,
                                   const std::string& descendant) {
  return {"<< /Type /Font /Subtype /Type0 /BaseFont /ABCDEF+Demo-Bd "
          "/Encoding /Identity-H /DescendantFonts [7 0 R] /ToUnicode 8 0 R " +
              own + " >>",
          Descriptor(descendant),
          "<< /Type /Font /Subtype /CIDFontType2 /BaseFont /ABCDEF+Demo-Bd "
          "/CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) "
          "/Supplement 0 >> /FontDescriptor 6 0 R /DW 600 >>",
          Stream("/CIDInit /ProcSet findresource begin 12 dict begin begincmap "
                 "/CMapName /Demo def /CMapType 2 def\n"
                 "1 begincodespacerange\n<0000> <FFFF>\nendcodespacerange\n"
                 "1 beginbfchar\n<4142> <0041>\nendbfchar\n"
                 "endcmap end end")};
}

void CheckFontFacts(pdfv1::PdfBackendService::Stub* stub,
                    const std::string& fixtures) {
  // Bit 19 (ForceBold), bit 7 (Italic) and bit 6 (Nonsymbolic).
  const uint32_t bold_italic = (1u << 18) | (1u << 6) | (1u << 5);
  const std::string flags = "/Flags " + std::to_string(bold_italic);
  const std::vector<FontCase> cases = {
      {"TrueType",
       {SimpleFont("TrueType"), Descriptor(flags + " /FontFamily (Demo Sans)")},
       pdfv1::FONT_KIND_TRUETYPE, bold_italic, "Demo Sans"},
      {"Type1 with a family written as a name",
       {SimpleFont("Type1"), Descriptor("/Flags 34 /FontFamily /DemoSerif")},
       pdfv1::FONT_KIND_TYPE1, 34, "DemoSerif"},
      {"standard Type1 without a descriptor",
       {"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>"},
       pdfv1::FONT_KIND_TYPE1, std::nullopt, std::nullopt},
      {"MMType1 with an empty family",
       {SimpleFont("MMType1"), Descriptor("/Flags 0 /FontFamily ()")},
       pdfv1::FONT_KIND_MM_TYPE1, 0, std::nullopt},
      {"unknown subtype, negative flags",
       {SimpleFont("Type9"), Descriptor("/Flags -1")},
       pdfv1::FONT_KIND_UNSPECIFIED, std::nullopt, std::nullopt},
      {"flags of more than 32 bits",
       {SimpleFont("TrueType"), Descriptor("/Flags 4294967296")},
       pdfv1::FONT_KIND_TRUETYPE, std::nullopt, std::nullopt},
      {"Type0 with its descendant's descriptor",
       Type0Font("", flags + " /FontFamily (Demo Wide)"),
       pdfv1::FONT_KIND_TYPE0, bold_italic, "Demo Wide"},
      {"Type0 with an empty descriptor of its own",
       Type0Font("/FontDescriptor << >>", flags + " /FontFamily (Demo Wide)"),
       pdfv1::FONT_KIND_TYPE0, bold_italic, "Demo Wide"},
      {"Type0 with flags of its own and its descendant's family",
       Type0Font("/FontDescriptor << /Flags 4 >>",
                 flags + " /FontFamily (Demo Wide)"),
       pdfv1::FONT_KIND_TYPE0, 4, "Demo Wide"},
      {"Type0 with damaged flags of its own",
       Type0Font("/FontDescriptor << /Flags -1 /FontFamily (Own) >>",
                 flags + " /FontFamily (Demo Wide)"),
       pdfv1::FONT_KIND_TYPE0, bold_italic, "Own"},
      {"a family that starts with a slash",
       {SimpleFont("TrueType"), Descriptor("/Flags 32 /FontFamily (/Demo)")},
       pdfv1::FONT_KIND_TRUETYPE, 32, "/Demo"},
      {"Type3",
       {"<< /Type /Font /Subtype /Type3 /Name /Drawn "
        "/FontBBox [0 0 1000 1000] /FontMatrix [0.001 0 0 0.001 0 0] "
        "/CharProcs << /a 6 0 R >> /Encoding << /Type /Encoding "
        "/Differences [65 /a /a] >> /FirstChar 65 /LastChar 66 "
        "/Widths [600 600] /Resources << >> >>",
        Stream("600 0 0 0 500 700 d1 0 0 500 700 re f")},
       pdfv1::FONT_KIND_TYPE3, std::nullopt, std::nullopt},
  };
  for (const FontCase& expected : cases) {
    const ParseResult result = Parse(
        stub, FontPdf(expected.objects),
        {pdfv1::PDF_FAMILY_TEXT_CELLS, pdfv1::PDF_FAMILY_FONTS});
    Check(result.status.ok(), expected.name + ": Parse is OK");
    Check(result.fonts.size() == 1 && result.font_count == 1,
          expected.name + ": one font, counted once");
    for (const auto& font : result.fonts) CheckFont(font, expected);
  }

  // The fixture the font-identity checks use: two TrueType subsets.
  const ParseResult shared =
      Parse(stub, ReadFile(fixtures + "/fonts.pdf"), {pdfv1::PDF_FAMILY_FONTS});
  Check(shared.status.ok() && !shared.fonts.empty() &&
            shared.font_count == shared.fonts.size(),
        "fonts.pdf: the trailer counts the fonts sent");
  for (const auto& font : shared.fonts) {
    CheckFont(font, {"fonts.pdf", {}, pdfv1::FONT_KIND_TRUETYPE, 32,
                     std::nullopt});
  }
}

// Checks which font each text cell points at, in the order of the cells.
void CheckCellFonts(pdfv1::PdfBackendService::Stub* stub,
                    const std::string& name,
                    const std::vector<std::string>& objects,
                    const std::vector<FontCase>& cells) {
  const ParseResult result = Parse(
      stub, Pdf(objects), {pdfv1::PDF_FAMILY_TEXT_CELLS, pdfv1::PDF_FAMILY_FONTS});
  Check(result.status.ok(), name + ": Parse is OK");
  Check(result.cell_fonts.size() == cells.size(),
        name + ": text cells, got " + std::to_string(result.cell_fonts.size()));
  if (result.cell_fonts.size() != cells.size()) return;
  for (std::size_t i = 0; i < cells.size(); ++i) {
    const pdfv1::FontRef* font = nullptr;
    for (const auto& ref : result.fonts) {
      if (ref.font_id() == result.cell_fonts[i]) font = &ref;
    }
    Check(font != nullptr, name + ": a cell's font is in the font table");
    if (font != nullptr) CheckFont(*font, cells[i]);
  }
}

void CheckSharedNames(pdfv1::PdfBackendService::Stub* stub) {
  // One name for a simple and a composite font, as word processors write it.
  std::vector<std::string> objects = {
      "<< /Type /Catalog /Pages 2 0 R >>",
      "<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 612 792] >>",
      "<< /Type /Page /Parent 2 0 R /Contents 4 0 R "
      "/Resources << /Font << /F1 5 0 R /F2 9 0 R >> >> >>",
      Stream("BT /F2 18 Tf 72 700 Td (AB) Tj ET "
             "BT /F1 18 Tf 72 600 Td (AB) Tj ET"),
  };
  for (const std::string& object : Type0Font("", "/Flags 4")) {
    objects.push_back(object);
  }
  objects.push_back("<< /Type /Font /Subtype /TrueType /BaseFont "
                    "/ABCDEF+Demo-Bd /FontDescriptor 10 0 R" + kSimple + " >>");
  objects.push_back(Descriptor("/Flags 32"));
  CheckCellFonts(stub, "one name for two fonts", objects,
                 {{"the simple font", {}, pdfv1::FONT_KIND_TRUETYPE, 32, {}},
                  {"the composite font", {}, pdfv1::FONT_KIND_TYPE0, 4, {}}});
}

// A resource name whose bytes are not UTF-8.
void CheckLegacyKey(pdfv1::PdfBackendService::Stub* stub) {
  CheckCellFonts(
      stub, "a resource name in a legacy encoding",
      {"<< /Type /Catalog /Pages 2 0 R >>",
       "<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 612 792] >>",
       "<< /Type /Page /Parent 2 0 R /Contents 4 0 R "
       "/Resources << /Font << /F#fc 5 0 R >> >> >>",
       Stream("BT /F#fc 18 Tf 72 700 Td (AB) Tj ET"), SimpleFont("Type1"),
       Descriptor("/Flags 34")},
      {{"its font", {}, pdfv1::FONT_KIND_TYPE1, 34, {}}});
}

std::string Form(const std::string& resources) {
  const std::string content = "BT /F1 12 Tf 5 5 Td (AB) Tj ET";
  return "<< /Type /XObject /Subtype /Form /BBox [0 0 100 20] /Resources << " +
         resources + " >> /Length " + std::to_string(content.size()) +
         " >>\nstream\n" + content + "\nendstream";
}

// Resources that lead back to themselves, which a walk over them must
// notice, and the states of an appearance, of which one is drawn.
void CheckResourceWalk(pdfv1::PdfBackendService::Stub* stub) {
  struct Case {
    std::string name;
    std::string page;        // Entries of the page's /Resources.
    std::string catalog;     // Entries of the catalog.
    std::string annotation;  // Entries of the annotation.
    std::vector<std::string> forms;  // Objects 9 and 10.
  };
  const std::string font = "/Font << /F1 5 0 R >> ";
  const std::string drawn = "/AP << /N 9 0 R >>";
  const std::string self = Form(font + "/XObject << /Me 9 0 R >>");
  const std::string plain = Form(font);
  const std::vector<Case> cases = {
      {"an appearance that names itself", font, "", drawn, {self, plain}},
      {"an appearance that is listed as a font", font, "", drawn,
       {Form("/Font << /F1 5 0 R /F2 9 0 R >>"), plain}},
      {"two appearances that name each other", font, "", drawn,
       {Form(font + "/XObject << /You 10 0 R >>"),
        Form(font + "/XObject << /Me 9 0 R >>")}},
      {"a state that is not drawn names itself", font, "",
       "/AS /On /AP << /N << /Off 9 0 R /On 10 0 R >> >>", {self, plain}},
      {"a state that is not drawn has another font", "", "",
       "/AS /On /AP << /N << /Off 9 0 R /On 10 0 R >> >>",
       {Form("/Font << /F1 11 0 R >>"), plain}},
      {"a state named by a string", "", "",
       "/AS (/On) /AP << /N << /Off 9 0 R /On 10 0 R >> >>",
       {Form("/Font << /F1 11 0 R >>"), plain}},
      {"resources that are also listed as a font", "/Font << /F0 9 0 R >>", "",
       "/AP << /N 10 0 R >>",
       {"<< " + font + ">>",
        "<< /Type /XObject /Subtype /Form /BBox [0 0 100 20] /Resources "
        "9 0 R /Length 30 >>\nstream\nBT /F1 12 Tf 5 5 Td (AB) Tj ET\n"
        "endstream"}},
      {"a form of the page that names itself",
       font + "/XObject << /Me 9 0 R >>", "", "", {self, plain}},
      {"a form of the default resources that names itself", "",
       "/AcroForm << /Fields [8 0 R] /DR << " + font +
           "/XObject << /Me 9 0 R >> >> >>",
       "/AP << /N 10 0 R >>", {self, Form("")}},
      {"an annotation under /Annot", "", "", drawn, {plain, plain}},
  };
  for (const Case& c : cases) {
    const bool misspelled = c.name == "an annotation under /Annot";
    const ParseResult result = Parse(
        stub,
        Pdf({"<< /Type /Catalog /Pages 2 0 R " + c.catalog + " >>",
             "<< /Type /Pages /Kids [3 0 R 12 0 R] /Count 2 "
             "/MediaBox [0 0 612 792] >>",
             "<< /Type /Page /Parent 2 0 R /Contents 4 0 R /Resources << " +
                 c.page + " >> /" + (misspelled ? "Annot" : "Annots") +
                 " [8 0 R] >>",
             Stream(" "), SimpleFont("Type1"),
             Descriptor("/Flags 262208 /FontFamily (Ann)"),
             Stream("BT /F1 18 Tf 72 700 Td (AB) Tj ET"),
             "<< /Type /Annot /Subtype /Widget /FT /Tx /T (name) /V (AB) "
             "/F 4 /DA (/F1 12 Tf 0 g) /Rect [72 700 172 720] " +
                 c.annotation + " >>",
             c.forms[0], c.forms[1],
             "<< /Type /Font /Subtype /TrueType /BaseFont /ABCDEF+Demo-Bd "
             "/FontDescriptor << /FontName /ABCDEF+Demo-Bd /Flags 32 >>" +
                 kSimple + " >>",
             "<< /Type /Page /Parent 2 0 R /Contents 7 0 R /Resources << " +
                 font + " >> >>"}),
        {pdfv1::PDF_FAMILY_TEXT_CELLS, pdfv1::PDF_FAMILY_FONTS});
    Check(result.status.ok(), c.name + ": Parse is OK");
    Check(result.fonts.size() == 1 && result.cell_fonts.size() == 1,
          c.name + ": one font and page 2's cell, got " +
              std::to_string(result.fonts.size()) + " and " +
              std::to_string(result.cell_fonts.size()));
    for (const auto& ref : result.fonts) {
      CheckFont(ref, {c.name, {}, pdfv1::FONT_KIND_TYPE1, 262208, "Ann"});
    }
  }
}

// An image over the pixel budget is refused before it is decoded, also
// when the dictionary that lists it is first met in another role.
void CheckHiddenImage(pdfv1::PdfBackendService::Stub* stub) {
  const auto form = [](const std::string& resources,
                       const std::string& content) {
    return "<< /Type /XObject /Subtype /Form /BBox [0 0 612 792] /Resources " +
           resources + " /Length " + std::to_string(content.size()) +
           " >>\nstream\n" + content + "\nendstream";
  };
  for (const std::string role : {"/Font", "/XObject", "/Pattern"}) {
    grpc::ClientContext ctx;
    pdfv1::RenderRequest request;
    request.mutable_document()->set_data(
        Pdf({"<< /Type /Catalog /Pages 2 0 R >>",
             "<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 612 792] >>",
             "<< /Type /Page /Parent 2 0 R /Contents 4 0 R /Resources << "
             "/XObject << /A 6 0 R /B 7 0 R /C 8 0 R >> >> >>",
             Stream("/A Do"),
             "<< /Type /XObject /Subtype /Image /Width 12000 /Height 12000 "
             "/ColorSpace /DeviceGray /BitsPerComponent 8 /Length 1 >>\n"
             "stream\n0\nendstream",
             form("9 0 R", "q 100 0 0 100 10 10 cm /Im Do Q"),
             form("<< " + role + " << /E 9 0 R >> >>", " "),
             form("<< /XObject << /S 6 0 R >> >>", " "),
             "<< /XObject << /Im 5 0 R >> >>"}));
    request.set_dpi(72.0);
    auto reader = stub->Render(&ctx, request);
    pdfv1::RenderResponse message;
    while (reader->Read(&message)) {
    }
    Check(reader->Finish().error_code() == grpc::StatusCode::RESOURCE_EXHAUSTED,
          "an oversized image is refused, its dictionary listed in " + role);
  }
}

// The font of an annotation's appearance: listed by the appearance itself,
// or only by the form's default resources. Its text is a form field and
// not a cell. Page 2 draws with the same font.
void CheckAnnotationFonts(pdfv1::PdfBackendService::Stub* stub) {
  const std::string fonts = "/Font << /F1 5 0 R >>";
  const std::string content = "BT /F1 12 Tf 5 5 Td (AB) Tj ET";
  for (const bool listed : {true, false}) {
    const FontCase bold{listed ? "a font of an appearance" : "a font of the form",
                        {}, pdfv1::FONT_KIND_TYPE1, 262208, "Ann"};
    const std::string own = listed ? fonts : "";
    const std::vector<std::string> objects = {
         "<< /Type /Catalog /Pages 2 0 R /AcroForm << /Fields [8 0 R] /DR << " +
             std::string(listed ? "" : fonts) + " >> >> >>",
         "<< /Type /Pages /Kids [3 0 R 4 0 R] /Count 2 "
         "/MediaBox [0 0 612 792] >>",
         "<< /Type /Page /Parent 2 0 R /Contents 10 0 R /Resources << >> "
         "/Annots [8 0 R] >>",
         "<< /Type /Page /Parent 2 0 R /Contents 7 0 R /Resources << " + fonts +
             " >> >>",
         SimpleFont("Type1"), Descriptor("/Flags 262208 /FontFamily (Ann)"),
         Stream(content),
         "<< /Type /Annot /Subtype /Widget /FT /Tx /T (name) /V (AB) /F 4 "
         "/DA (/F1 12 Tf 0 g) /Rect [72 700 172 720] /AP << /N 9 0 R >> >>",
         "<< /Type /XObject /Subtype /Form /BBox [0 0 100 20] /Resources << " +
             own + " >> /Length " + std::to_string(content.size()) +
             " >>\nstream\n" + content + "\nendstream",
         Stream(" ")};
    const ParseResult result = Parse(
        stub, Pdf(objects),
        {pdfv1::PDF_FAMILY_TEXT_CELLS, pdfv1::PDF_FAMILY_FONTS});
    Check(result.status.ok(), bold.name + ": Parse is OK");
    Check(result.fonts.size() == 1 && result.font_count == 1,
          bold.name + ": one font for both pages, got " +
              std::to_string(result.fonts.size()));
    for (const auto& font : result.fonts) CheckFont(font, bold);
    Check(result.cell_fonts.size() == 1 && result.fonts.size() == 1 &&
              result.cell_fonts[0] == result.fonts[0].font_id(),
          bold.name + ": page 2's cell has that font");
  }
}

pdfv1::LoadStatus ProbeStatus(pdfv1::PdfBackendService::Stub* stub,
                              const std::string& data,
                              const std::string& name) {
  grpc::ClientContext ctx;
  pdfv1::ProbeRequest request;
  request.mutable_document()->set_data(data);
  pdfv1::ProbeResponse response;
  Check(stub->Probe(&ctx, request, &response).ok(), name + ": Probe is OK");
  return response.capabilities().load_status();
}

// Every raster of the document, serialized, with the head's load status.
std::string Rasters(pdfv1::PdfBackendService::Stub* stub,
                    const std::string& data, pdfv1::LoadStatus* load_status,
                    const std::string& name) {
  grpc::ClientContext ctx;
  pdfv1::RenderRequest request;
  request.mutable_document()->set_data(data);
  request.set_dpi(72.0);
  auto reader = stub->Render(&ctx, request);
  pdfv1::RenderResponse message;
  std::string rasters;
  // Render sends a head only to say why there is no raster.
  *load_status = pdfv1::LOAD_STATUS_OK;
  while (reader->Read(&message)) {
    if (message.has_head()) *load_status = message.head().load_status();
    if (message.has_raster()) rasters += message.raster().SerializeAsString();
  }
  Check(reader->Finish().ok(), name + ": Render is OK");
  return rasters;
}

void CheckHeaderOffsets(pdfv1::PdfBackendService::Stub* stub,
                        const std::string& hello) {
  const std::vector<pdfv1::PdfFamily> cells = {pdfv1::PDF_FAMILY_TEXT_CELLS};
  const ParseResult plain = Parse(stub, hello, cells);
  pdfv1::LoadStatus render_status = pdfv1::LOAD_STATUS_UNSPECIFIED;
  const std::string rasters = Rasters(stub, hello, &render_status, "hello.pdf");
  Check(plain.load_status == pdfv1::LOAD_STATUS_OK && plain.cells > 0 &&
            !rasters.empty(),
        "hello.pdf has text cells and a raster");

  struct Case {
    std::string name;
    std::string data;
    pdfv1::LoadStatus status;
  };
  const std::vector<Case> cases = {
      {"byte order mark", "\xEF\xBB\xBF" + hello, pdfv1::LOAD_STATUS_OK},
      {"37 junk bytes", "HTTP/1.1 200 OK; not part of the PDF\n" + hello,
       pdfv1::LOAD_STATUS_OK},
      {"header at byte 1023", std::string(1023, '\n') + hello,
       pdfv1::LOAD_STATUS_OK},
      {"header at byte 1024", std::string(1024, '\n') + hello,
       pdfv1::LOAD_STATUS_NOT_PDF},
      {"no header", "not a pdf", pdfv1::LOAD_STATUS_NOT_PDF},
      {"a cut header", "%PDF", pdfv1::LOAD_STATUS_NOT_PDF},
      {"no bytes but the header", "junk\n%PDF-1.7\n",
       pdfv1::LOAD_STATUS_CORRUPT},
  };
  for (const Case& c : cases) {
    const std::string want = " is " + pdfv1::LoadStatus_Name(c.status);
    Check(ProbeStatus(stub, c.data, c.name) == c.status,
          c.name + ": Probe" + want);
    const ParseResult parsed = Parse(stub, c.data, cells);
    Check(parsed.status.ok() && parsed.load_status == c.status,
          c.name + ": Parse" + want);
    pdfv1::LoadStatus rendered = pdfv1::LOAD_STATUS_UNSPECIFIED;
    const std::string pixels = Rasters(stub, c.data, &rendered, c.name);
    Check(rendered == c.status, c.name + ": Render" + want);
    if (c.status != pdfv1::LOAD_STATUS_OK) {
      Check(pixels.empty(), c.name + ": no raster");
      continue;
    }
    Check(parsed.pages == plain.pages,
          c.name + ": the same pages and text cells");
    Check(pixels == rasters, c.name + ": the same raster");
  }
}

// A cell says at what size its text is drawn, however the document sets it:
// with Tf, the text matrix or the matrix around it.
void CheckFontSizes(pdfv1::PdfBackendService::Stub* stub) {
  struct Case {
    std::string name;
    std::string content;
    std::vector<double> sizes;
  };
  const std::vector<Case> cases = {
      {"Tf", "BT /F1 18 Tf 72 700 Td (AB) Tj ET", {18}},
      {"a fraction", "BT /F1 9.96 Tf 72 700 Td (AB) Tj ET", {9.96}},
      {"text matrix", "BT /F1 1 Tf 12 0 0 12 72 700 Tm (AB) Tj ET", {12}},
      {"matrix around the text",
       "q 2 0 0 2 0 0 cm BT /F1 9 Tf 36 350 Td (AB) Tj ET Q", {18}},
      {"turned text", "BT /F1 1 Tf 0 14 -14 0 72 300 Tm (AB) Tj ET", {14}},
      {"narrowed text", "BT 50 Tz /F1 16 Tf 72 700 Td (AB) Tj ET", {16}},
      {"a heading and its text",
       "BT /F1 24 Tf 72 700 Td (AB) Tj ET BT /F1 10 Tf 72 660 Td (AB) Tj ET",
       {24, 10}},
      {"one line in two pieces",
       "BT /F1 11 Tf 72 700 Td (AB) Tj (AB) Tj ET", {11}},
      {"no text", "0 0 10 10 re f", {}},
  };
  for (const Case& c : cases) {
    const ParseResult parsed = Parse(
        stub,
        Pdf({"<< /Type /Catalog /Pages 2 0 R >>",
             "<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 612 792] >>",
             "<< /Type /Page /Parent 2 0 R /Contents 4 0 R "
             "/Resources << /Font << /F1 5 0 R >> >> >>",
             Stream(c.content),
             "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>"}),
        {pdfv1::PDF_FAMILY_TEXT_CELLS});
    std::string got;
    for (double size : parsed.cell_sizes) got += " " + std::to_string(size);
    bool same = parsed.cell_sizes.size() == c.sizes.size();
    for (std::size_t i = 0; same && i < c.sizes.size(); ++i) {
      same = std::fabs(parsed.cell_sizes[i] - c.sizes[i]) < 0.01;
    }
    Check(parsed.status.ok() && same,
          "font size, " + c.name + ": got" + (got.empty() ? " none" : got));
  }
}

// The XMP packet arrives as the document stores it, whatever is in it, and
// one that cannot be read is said to be missing.
void CheckXmpPacket(pdfv1::PdfBackendService::Stub* stub) {
  const auto with_metadata = [](const std::string& catalog_entry,
                                const std::string& metadata) {
    return Pdf({"<< /Type /Catalog /Pages 2 0 R " + catalog_entry + " >>",
                "<< /Type /Pages /Kids [3 0 R] /Count 1 "
                "/MediaBox [0 0 612 792] >>",
                "<< /Type /Page /Parent 2 0 R >>", metadata});
  };
  const std::string start = "<?xpacket begin=\"\"?>\n<x:xmpmeta>\r\n  <a>1  2</a>";
  const std::string end = "\n</x:xmpmeta>\n<?xpacket end=\"w\"?>";
  struct Case {
    std::string name;
    std::string packet;
  };
  // Writers pad the packet with blanks so that it can be edited in place.
  for (const Case& c : {Case{"a small packet", start + end},
                        Case{"two megabytes of blanks",
                             start + std::string(2 << 20, ' ') + end},
                        Case{"two megabytes of line ends",
                             start + std::string(2 << 20, '\n') + end}}) {
    const ParseResult parsed =
        Parse(stub, with_metadata("/Metadata 4 0 R", Stream(c.packet)),
              {pdfv1::PDF_FAMILY_DOC_METADATA});
    Check(parsed.status.ok() && parsed.load_status == pdfv1::LOAD_STATUS_OK &&
              parsed.doc_meta.xmp_xml() == c.packet && parsed.warnings.empty(),
          "XMP, " + c.name + ": the document's own bytes, got " +
              std::to_string(parsed.doc_meta.xmp_xml().size()) + " of " +
              std::to_string(c.packet.size()));
  }
  {
    const ParseResult parsed = Parse(
        stub,
        with_metadata("/Metadata 4 0 R",
                      "<< /Length 7 /Filter /FlateDecode >>\nstream\n"
                      "no zlib\nendstream"),
        {pdfv1::PDF_FAMILY_DOC_METADATA});
    bool said = false;
    for (const std::string& warning : parsed.warnings) {
      said = said || warning.find("XMP") != std::string::npos;
    }
    Check(parsed.status.ok() && !parsed.doc_meta.has_xmp_xml() && said,
          "XMP: a packet that does not decode is said to be left out");
  }
  {
    const ParseResult parsed =
        Parse(stub, with_metadata("", "null"), {pdfv1::PDF_FAMILY_DOC_METADATA});
    Check(parsed.status.ok() && !parsed.doc_meta.has_xmp_xml() &&
              parsed.warnings.empty(),
          "XMP: a document without a packet has none, and no warning");
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 3) {
    std::fprintf(stderr, "usage: %s <fixtures dir> <resources dir>\n", argv[0]);
    return 2;
  }
  const std::string fixtures = argv[1];
  const std::string hello = ReadFile(fixtures + "/hello.pdf");
  Check(!hello.empty(), "hello.pdf read");

  grpc_qparse::InitEngine(argv[2]);
  grpc_qparse::QparseServiceImpl service;
  grpc::ServerBuilder builder;
  int port = 0;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(),
                           &port);
  builder.RegisterService(&service);
  const std::unique_ptr<grpc::Server> server = builder.BuildAndStart();
  Check(server != nullptr && port != 0, "server started");
  if (failures > 0) return 1;
  auto stub = pdfv1::PdfBackendService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port),
                          grpc::InsecureChannelCredentials()));

  CheckFontFacts(stub.get(), fixtures);
  CheckSharedNames(stub.get());
  CheckLegacyKey(stub.get());
  CheckAnnotationFonts(stub.get());
  CheckResourceWalk(stub.get());
  CheckHiddenImage(stub.get());
  CheckHeaderOffsets(stub.get(), hello);
  CheckFontSizes(stub.get());
  CheckXmpPacket(stub.get());

  server->Shutdown();
  if (failures == 0) std::printf("font and header test passed\n");
  return failures == 0 ? 0 : 1;
}
