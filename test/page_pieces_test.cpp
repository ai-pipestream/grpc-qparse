// A page of Parse too large for one message: it comes in several, each
// within the bound, and nothing is lost, repeated or out of order.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include <grpcpp/grpcpp.h>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.h"
#include "page_pieces.h"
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

// One page with this content, and Helvetica as /F1.
std::string PagePdf(const std::string& content) {
  const std::string body[] = {
      "<< /Type /Catalog /Pages 2 0 R >>",
      "<< /Type /Pages /Kids [3 0 R] /Count 1 >>",
      "<< /Type /Page /Parent 2 0 R /MediaBox [0 0 612 792] /Contents 4 0 R "
      "/Resources << /Font << /F1 5 0 R >> >> >>",
      "<< /Length " + std::to_string(content.size()) + " >>\nstream\n" +
          content + "\nendstream",
      "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>"};
  std::string out = "%PDF-1.7\n";
  std::string xref = "xref\n0 6\n0000000000 65535 f \n";
  int number = 1;
  for (const std::string& object : body) {
    char entry[21];
    std::snprintf(entry, sizeof(entry), "%010zu 00000 n \n", out.size());
    xref += entry;
    out += std::to_string(number++) + " 0 obj\n" + object + "\nendobj\n";
  }
  const std::string start = std::to_string(out.size());
  return out + xref + "trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n" +
         start + "\n%%EOF\n";
}

struct Parsed {
  grpc::Status status;
  std::vector<pdfv1::ParseResponse> messages;
  uint64_t Count(pdfv1::PdfFamily family) const {
    for (const auto& entry : messages.back().trailer().counts()) {
      if (entry.family() == family) return entry.count();
    }
    return 0;
  }
};

// A client that leaves its message limit at gRPC's default of 4 MiB.
Parsed Parse(pdfv1::PdfBackendService::Stub* stub, const std::string& pdf) {
  Parsed out;
  grpc::ClientContext ctx;
  pdfv1::ParseRequest request;
  request.mutable_document()->set_data(pdf);
  auto reader = stub->Parse(&ctx, request);
  pdfv1::ParseResponse msg;
  while (reader->Read(&msg)) out.messages.push_back(msg);
  out.status = reader->Finish();
  return out;
}

void CheckLargePage(pdfv1::PdfBackendService::Stub* stub) {
  constexpr int kLines = 300000;
  std::string content;
  for (int i = 0; i < 50; ++i) {
    content += "BT /F1 9 Tf 72 " + std::to_string(760 - i * 12) +
               " Td (line " + std::to_string(i) + ") Tj ET\n";
  }
  for (int i = 0; i < kLines; ++i) {
    content += std::to_string(i % 600) + " " + std::to_string(i / 600) +
               " m " + std::to_string(i % 600 + 1) + " 700 l S\n";
  }
  const Parsed parsed = Parse(stub, PagePdf(content));
  Check(parsed.status.ok(), "a page of 300000 lines reaches a client with the "
                            "default limit: " + parsed.status.error_message());
  if (!parsed.status.ok()) return;
  uint64_t shapes = 0;
  uint64_t cells = 0;
  int pieces = 0;
  bool ordered = true;
  for (const pdfv1::ParseResponse& msg : parsed.messages) {
    if (!msg.has_page()) continue;
    ++pieces;
    Check(msg.ByteSizeLong() <= grpc_qparse::kPagePieceBytes,
          "a message is within the bound");
    Check(msg.page().page_index() == 0, "every message names the page");
    ordered = ordered && (msg.page().text_cells_size() == 0 || shapes == 0);
    cells += static_cast<uint64_t>(msg.page().text_cells_size());
    shapes += static_cast<uint64_t>(msg.page().shapes_size());
  }
  Check(pieces > 1, "the page comes in several messages");
  Check(ordered, "no text cell comes after a shape");
  Check(cells == 50 && cells == parsed.Count(pdfv1::PDF_FAMILY_TEXT_CELLS),
        "every cell arrives, and the trailer counts them");
  Check(shapes == kLines &&
            shapes == parsed.Count(pdfv1::PDF_FAMILY_VECTOR_SHAPES),
        "every shape arrives, and the trailer counts them: " +
            std::to_string(shapes));
}

void CheckSmallPages(pdfv1::PdfBackendService::Stub* stub,
                     const std::string& fixtures) {
  for (const char* name : {"hello.pdf", "frames.pdf", "fonts.pdf"}) {
    const Parsed parsed = Parse(stub, ReadFile(fixtures + "/" + name));
    Check(parsed.status.ok(), std::string(name) + " parses");
    std::map<uint32_t, int> messages_of;
    std::set<uint32_t> announced;
    for (const pdfv1::ParseResponse& msg : parsed.messages) {
      for (const auto& font : msg.fonts().fonts()) announced.insert(font.font_id());
      if (!msg.has_page()) continue;
      ++messages_of[msg.page().page_index()];
      for (const auto& cell : msg.page().text_cells()) {
        Check(!cell.has_font_id() || announced.count(cell.font_id()) > 0,
              std::string(name) + ": a font is announced before its cells");
      }
    }
    Check(messages_of.size() ==
              static_cast<std::size_t>(
                  parsed.messages.front().header().pages_size()),
          std::string(name) + ": every page has a message");
    for (const auto& [page, count] : messages_of) {
      Check(count == 1, std::string(name) + ": page " + std::to_string(page) +
                            " is one message");
    }
  }
}

// Items of every family, numbered in the order they must come back in.
pdfv1::ParseResponse NumberedPage(int each) {
  pdfv1::ParseResponse message;
  pdfv1::PageChunk* page = message.mutable_page();
  page->set_page_index(7);
  for (int i = 0; i < each; ++i) {
    page->add_text_cells()->mutable_bbox()->set_x0(i);
    page->add_shapes()->set_line_width(i);
    page->add_images()->mutable_bbox()->set_x0(i);
    page->add_hyperlinks()->mutable_bbox()->set_x0(i);
    page->add_form_fields()->set_name(std::to_string(i));
  }
  return message;
}

void CheckPieces() {
  constexpr int kEach = 40;
  const pdfv1::ParseResponse whole = NumberedPage(kEach);
  // From one item a message to all in one.
  for (std::size_t bound = 1; bound < 2 * whole.ByteSizeLong(); bound += 7) {
    pdfv1::ParseResponse message = whole;
    pdfv1::ParseResponse joined;
    std::size_t largest = 0;
    int single = 0;
    bool empty = false;
    Check(grpc_qparse::SendPage(&message, bound,
                                [&](pdfv1::ParseResponse* piece) {
                                  const auto& page = piece->page();
                                  const int items =
                                      page.text_cells_size() +
                                      page.shapes_size() + page.images_size() +
                                      page.hyperlinks_size() +
                                      page.form_fields_size();
                                  empty |= items == 0;
                                  if (items == 1) {
                                    ++single;
                                  } else {
                                    largest = std::max(largest,
                                                       piece->ByteSizeLong());
                                  }
                                  joined.MergeFrom(*piece);
                                  return true;
                                }),
          "the page is sent");
    Check(joined.SerializeAsString() == whole.SerializeAsString(),
          "the pieces add up to the page, bound " + std::to_string(bound));
    Check(largest <= bound && !empty,
          "a piece keeps the bound " + std::to_string(bound));
    Check(bound > 1 || single == 5 * kEach,
          "an item over the bound travels alone");
  }

  // A client that is gone gets no further message.
  pdfv1::ParseResponse message = whole;
  int sent = 0;
  Check(!grpc_qparse::SendPage(&message, 200,
                               [&](pdfv1::ParseResponse*) {
                                 return ++sent < 3;
                               }) &&
            sent == 3,
        "sending stops at the message that is refused");

  // An empty page is one empty message.
  pdfv1::ParseResponse empty_page;
  empty_page.mutable_page();
  sent = 0;
  Check(grpc_qparse::SendPage(&empty_page, 200,
                              [&](pdfv1::ParseResponse* piece) {
                                ++sent;
                                return piece->has_page();
                              }) &&
            sent == 1,
        "an empty page is one message");
}

void CheckEnvironment() {
  const char* name = "GRPC_QPARSE_PAGE_MESSAGE_BYTES";
  unsetenv(name);
  Check(grpc_qparse::PagePieceBytesFromEnv() == grpc_qparse::kPagePieceBytes,
        "4 MiB by default");
  setenv(name, "100000", 1);
  Check(grpc_qparse::PagePieceBytesFromEnv() == 100000, "the bound is read");
  setenv(name, "10", 1);
  Check(grpc_qparse::PagePieceBytesFromEnv() == 65536, "64 KiB at least");
  for (const char* bad : {"0", "-5", "4M", ""}) {
    setenv(name, bad, 1);
    Check(grpc_qparse::PagePieceBytesFromEnv() == grpc_qparse::kPagePieceBytes,
          std::string("the default stays for \"") + bad + "\"");
  }
  unsetenv(name);
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 3) {
    std::fprintf(stderr, "usage: %s <fixtures dir> <resources dir>\n", argv[0]);
    return 2;
  }
  grpc_qparse::InitEngine(argv[2]);
  grpc_qparse::QparseServiceImpl service;
  grpc::ServerBuilder builder;
  int port = 0;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(),
                           &port);
  builder.SetMaxReceiveMessageSize(-1);  // The large page is a large request.
  builder.RegisterService(&service);
  const std::unique_ptr<grpc::Server> server = builder.BuildAndStart();
  Check(server != nullptr && port != 0, "server started");
  if (failures > 0) return 1;
  auto stub = pdfv1::PdfBackendService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port),
                          grpc::InsecureChannelCredentials()));
  CheckLargePage(stub.get());
  CheckSmallPages(stub.get(), argv[1]);
  CheckPieces();
  CheckEnvironment();
  server->Shutdown();
  if (failures == 0) std::printf("page pieces test passed\n");
  return failures == 0 ? 0 : 1;
}
