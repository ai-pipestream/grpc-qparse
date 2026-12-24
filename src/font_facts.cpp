#include "font_facts.h"

#include <limits>
#include <utility>

namespace grpc_qparse {

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

namespace {

QPDFObjectHandle DescendantFont(QPDFObjectHandle font) {
  QPDFObjectHandle descendants = DictionaryKey(font, "/DescendantFonts");
  if (descendants.isArray() && descendants.getArrayNItems() > 0) {
    return descendants.getArrayItem(0);
  }
  return QPDFObjectHandle::newNull();
}

// A font's name as the document writes it, from the places the engine
// looks for one, in its order. A name is bytes, in any encoding.
std::string WrittenFontName(QPDFObjectHandle font) {
  const QPDFObjectHandle descendant = DescendantFont(font);
  for (QPDFObjectHandle candidate :
       {DictionaryKey(DictionaryKey(font, "/FontDescriptor"), "/FontName"),
        DictionaryKey(DictionaryKey(descendant, "/FontDescriptor"),
                      "/FontName"),
        DictionaryKey(font, "/Name"), DictionaryKey(font, "/BaseFont"),
        DictionaryKey(descendant, "/BaseFont")}) {
    if (auto name = NameOrString(candidate)) return *name;
  }
  return "null";
}

pdfv1::FontKind KindOf(QPDFObjectHandle font) {
  const QPDFObjectHandle subtype = DictionaryKey(font, "/Subtype");
  for (const auto& [name, kind] :
       {std::pair{"/Type1", pdfv1::FONT_KIND_TYPE1},
        std::pair{"/TrueType", pdfv1::FONT_KIND_TRUETYPE},
        std::pair{"/Type0", pdfv1::FONT_KIND_TYPE0},
        std::pair{"/Type3", pdfv1::FONT_KIND_TYPE3},
        std::pair{"/MMType1", pdfv1::FONT_KIND_MM_TYPE1}}) {
    if (subtype.isNameAndEquals(name)) return kind;
  }
  return pdfv1::FONT_KIND_UNSPECIFIED;
}

std::optional<std::string> FamilyIn(QPDFObjectHandle descriptor) {
  const QPDFObjectHandle written = DictionaryKey(descriptor, "/FontFamily");
  std::optional<std::string> family = NameOrString(written);
  if (!family.has_value()) return std::nullopt;
  if (written.isName()) family->erase(0, 1);  // The slash.
  if (family->empty()) return std::nullopt;
  return family;
}

std::optional<uint32_t> FlagsIn(QPDFObjectHandle descriptor) {
  const QPDFObjectHandle flags = DictionaryKey(descriptor, "/Flags");
  if (!flags.isInteger()) return std::nullopt;
  // Flags no 32-bit field can hold are damage, not a bit set to pass on.
  const long long value = flags.getIntValue();
  if (value < 0 || value > std::numeric_limits<uint32_t>::max()) {
    return std::nullopt;
  }
  return static_cast<uint32_t>(value);
}

}  // namespace

std::optional<std::string> NameOrString(QPDFObjectHandle object) {
  if (object.isName()) return object.getName();
  if (object.isString()) return object.getUTF8Value();
  return std::nullopt;
}

QPDFObjectHandle DictionaryKey(QPDFObjectHandle dictionary, const char* key) {
  return dictionary.isDictionary() ? dictionary.getKey(key)
                                   : QPDFObjectHandle::newNull();
}

std::vector<QPDFObjectHandle> ProgramStreamsOf(QPDFObjectHandle font) {
  std::vector<QPDFObjectHandle> programs;
  const QPDFObjectHandle descendant = DescendantFont(font);
  for (QPDFObjectHandle dictionary :
       {DictionaryKey(font, "/FontDescriptor"),
        DictionaryKey(descendant, "/FontDescriptor"), font, descendant}) {
    for (const char* key : {"/FontFile", "/FontFile2", "/FontFile3"}) {
      QPDFObjectHandle program = DictionaryKey(dictionary, key);
      if (program.isStream()) programs.push_back(program);
    }
  }
  return programs;
}

FontFacts ReadFontFacts(QPDFObjectHandle font) {
  FontFacts facts;
  facts.embedded = !ProgramStreamsOf(font).empty();
  facts.written_name = WrittenFontName(font);
  facts.kind = KindOf(font);

  // Each entry on its own, like the name: a damaged Type0 font can have a
  // descriptor too, without what its descendant's says.
  for (QPDFObjectHandle dictionary : {font, DescendantFont(font)}) {
    const QPDFObjectHandle descriptor =
        DictionaryKey(dictionary, "/FontDescriptor");
    if (!facts.family.has_value()) {
      facts.family = FamilyIn(descriptor);
    }
    if (!facts.descriptor_flags.has_value()) {
      facts.descriptor_flags = FlagsIn(descriptor);
    }
  }
  return facts;
}

}  // namespace grpc_qparse
