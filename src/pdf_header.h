#ifndef GRPC_QPARSE_PDF_HEADER_H_
#define GRPC_QPARSE_PDF_HEADER_H_

#include <cstddef>
#include <string_view>

namespace grpc_qparse {

// Whether the document has a %PDF- header where qpdf looks for one: starting
// in the first 1024 bytes. qpdf counts the file's offsets from the header, so
// bytes in front of it do no harm.
inline bool HasPdfHeader(std::string_view data) {
  constexpr std::string_view kMarker = "%PDF-";
  constexpr std::size_t kLastStart = 1023;
  return data.substr(0, kLastStart + kMarker.size()).find(kMarker) !=
         std::string_view::npos;
}

}  // namespace grpc_qparse

#endif  // GRPC_QPARSE_PDF_HEADER_H_
