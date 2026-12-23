#ifndef GRPC_QPARSE_FONT_FACTS_H_
#define GRPC_QPARSE_FONT_FACTS_H_

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include <qpdf/QPDFObjectHandle.hh>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_types.pb.h"

// What a font dictionary says of its font, read from the call's qpdf handle.
// The dictionaries alone are read, so it holds whether or not the call
// decodes font programs.

namespace grpc_qparse {

struct FontFacts {
  // Whether the dictionary embeds a program.
  bool embedded = false;
  // The name as written, where the engine's form of it lost bytes.
  std::string written_name;
  // The dictionary's /Subtype; a name the contract has no value for stays
  // FONT_KIND_UNSPECIFIED.
  ai::protomolt::parse::pdf::v1::FontKind kind =
      ai::protomolt::parse::pdf::v1::FONT_KIND_UNSPECIFIED;
  // /FontFamily and /Flags of the font's descriptor, or of its Type0
  // descendant's. Unset when the descriptor does not carry them.
  std::optional<std::string> family;
  std::optional<uint32_t> descriptor_flags;
};

FontFacts ReadFontFacts(QPDFObjectHandle font);

// The streams a font dictionary can take its program from: a /FontFile,
// /FontFile2 or /FontFile3 stream on its descriptor or its Type0
// descendant's, or on either dictionary itself, wherever the engine looks
// for one (page_font.h init_font_program).
std::vector<QPDFObjectHandle> ProgramStreamsOf(QPDFObjectHandle font);

// The text of a name, slash included, or of a string: the engine takes
// either where a document should have a name.
std::optional<std::string> NameOrString(QPDFObjectHandle object);

// The value under key, or null when the object is no dictionary.
QPDFObjectHandle DictionaryKey(QPDFObjectHandle dictionary, const char* key);

}  // namespace grpc_qparse

#endif  // GRPC_QPARSE_FONT_FACTS_H_
