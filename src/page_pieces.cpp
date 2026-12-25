#include "page_pieces.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <utility>

#include <google/protobuf/repeated_ptr_field.h>

namespace grpc_qparse {
namespace {

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

constexpr std::size_t kLeastPieceBytes = std::size_t{64} << 10;
// The most a message field adds to its own bytes: a tag of one byte (the
// fields here are below 16) and a length of at most five.
constexpr std::size_t kFieldOverhead = 6;

class PieceWriter {
 public:
  PieceWriter(pdfv1::ParseResponse* first, std::size_t max_bytes,
              const std::function<bool(pdfv1::ParseResponse*)>& send)
      : page_index_(first->page().page_index()),
        max_bytes_(max_bytes),
        send_(send),
        piece_(std::move(*first)),
        size_(piece_.ByteSizeLong() + kFieldOverhead) {}

  template <typename Item>
  bool Add(google::protobuf::RepeatedPtrField<Item>* items,
           google::protobuf::RepeatedPtrField<Item>* (pdfv1::PageChunk::*field)()) {
    // Taken from the end, an item changes hands without a copy.
    std::reverse(items->pointer_begin(), items->pointer_end());
    while (!items->empty()) {
      const std::size_t bytes =
          items->Get(items->size() - 1).ByteSizeLong() + kFieldOverhead;
      if (has_items_ && size_ + bytes > max_bytes_ && !Flush()) return false;
      (piece_.mutable_page()->*field)()->AddAllocated(items->ReleaseLast());
      size_ += bytes;
      has_items_ = true;
    }
    return true;
  }

  bool Flush() {
    if (!send_(&piece_)) return false;
    piece_ = pdfv1::ParseResponse();
    piece_.mutable_page()->set_page_index(page_index_);
    size_ = piece_.ByteSizeLong() + kFieldOverhead;
    has_items_ = false;
    return true;
  }

 private:
  const uint32_t page_index_;
  const std::size_t max_bytes_;
  const std::function<bool(pdfv1::ParseResponse*)>& send_;
  pdfv1::ParseResponse piece_;
  std::size_t size_;
  bool has_items_ = false;
};

}  // namespace

std::size_t PagePieceBytesFromEnv() {
  const char* value = std::getenv("GRPC_QPARSE_PAGE_MESSAGE_BYTES");
  if (value == nullptr || *value == '\0' || *value == '-') {
    return kPagePieceBytes;
  }
  char* end = nullptr;
  const unsigned long long parsed = std::strtoull(value, &end, 10);
  if (end == value || *end != '\0' || parsed == 0) return kPagePieceBytes;
  return std::max<std::size_t>(parsed, kLeastPieceBytes);
}

bool SendPage(pdfv1::ParseResponse* message, std::size_t max_bytes,
              const std::function<bool(pdfv1::ParseResponse*)>& send) {
  if (message->ByteSizeLong() <= max_bytes) return send(message);
  pdfv1::PageChunk* page = message->mutable_page();
  auto cells = std::move(*page->mutable_text_cells());
  auto shapes = std::move(*page->mutable_shapes());
  auto images = std::move(*page->mutable_images());
  auto links = std::move(*page->mutable_hyperlinks());
  auto fields = std::move(*page->mutable_form_fields());
  page->clear_text_cells();
  page->clear_shapes();
  page->clear_images();
  page->clear_hyperlinks();
  page->clear_form_fields();
  PieceWriter pieces(message, max_bytes, send);
  return pieces.Add(&cells, &pdfv1::PageChunk::mutable_text_cells) &&
         pieces.Add(&shapes, &pdfv1::PageChunk::mutable_shapes) &&
         pieces.Add(&images, &pdfv1::PageChunk::mutable_images) &&
         pieces.Add(&links, &pdfv1::PageChunk::mutable_hyperlinks) &&
         pieces.Add(&fields, &pdfv1::PageChunk::mutable_form_fields) &&
         pieces.Flush();
}

}  // namespace grpc_qparse
