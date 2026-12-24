#ifndef GRPC_QPARSE_RESOURCE_WALK_H_
#define GRPC_QPARSE_RESOURCE_WALK_H_

#include <set>
#include <string>
#include <utility>
#include <vector>

#include <qpdf/QPDFObjGen.hh>
#include <qpdf/QPDFObjectHandle.hh>

namespace grpc_qparse {

// Every resource dictionary that content can draw from: those added, and
// those of the form XObjects, tiling patterns and Type3 fonts they reach.
// Each object is visited once in the life of the walk for each role it has,
// however many others name it, itself included. A worklist rather than recursion, so a deep
// chain of nested forms cannot exhaust the stack.
class ResourceWalk {
 public:
  // Adds a resource dictionary and what it reaches.
  void AddResources(QPDFObjectHandle resources);
  // Adds the resources of a content stream, such as an appearance.
  void AddContent(QPDFObjectHandle stream);

  // The dictionaries, those of an earlier Add first.
  const std::vector<QPDFObjectHandle>& found() const { return found_; }

  // The fonts the dictionaries list, each with its resource name. A /Font
  // dictionary that several of them share is read once.
  std::vector<std::pair<std::string, QPDFObjectHandle>> Fonts() const;

 private:
  // Follows what is pending until nothing is.
  void Run();
  // Queues the resources of a stream or a font, unless it was seen before.
  void Queue(QPDFObjectHandle owner);

  std::vector<QPDFObjectHandle> found_;
  std::vector<QPDFObjectHandle> pending_;
  // What was visited, apart for each role an object can have: a damaged or
  // hostile document can use one object in several.
  std::set<QPDFObjGen> seen_owners_;     // Streams and fonts.
  std::set<QPDFObjGen> seen_resources_;  // Resource dictionaries.
  std::set<QPDFObjGen> seen_entries_;    // /Font, /XObject and /Pattern.
};

}  // namespace grpc_qparse

#endif  // GRPC_QPARSE_RESOURCE_WALK_H_
