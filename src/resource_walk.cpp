#include "resource_walk.h"

namespace grpc_qparse {

namespace {

// Whether the object was not in seen yet. A direct object always counts as
// new: it is part of the one object that holds it, so a cycle always passes
// through an indirect one.
bool FirstVisit(std::set<QPDFObjGen>* seen, QPDFObjectHandle object) {
  return !object.isIndirect() || seen->insert(object.getObjGen()).second;
}

}  // namespace

void ResourceWalk::AddResources(QPDFObjectHandle resources) {
  pending_.push_back(resources);
  Run();
}

void ResourceWalk::AddContent(QPDFObjectHandle stream) {
  Queue(stream);
  Run();
}

void ResourceWalk::Queue(QPDFObjectHandle owner) {
  // The stream is what is remembered, not its dictionary: that one is
  // direct, and a stream can name itself.
  if (!owner.isStream() && !owner.isDictionary()) return;
  if (!FirstVisit(&seen_owners_, owner)) return;
  if (owner.isStream()) owner = owner.getDict();
  pending_.push_back(owner.getKey("/Resources"));
}

void ResourceWalk::Run() {
  while (!pending_.empty()) {
    QPDFObjectHandle current = pending_.back();
    pending_.pop_back();
    if (!current.isDictionary() || !FirstVisit(&seen_resources_, current)) continue;
    found_.push_back(current);
    for (const char* category : {"/Font", "/XObject", "/Pattern"}) {
      QPDFObjectHandle entries = current.getKey(category);
      if (!entries.isDictionary() || !FirstVisit(&seen_entries_, entries)) {
        continue;
      }
      for (const std::string& key : entries.getKeys()) {
        Queue(entries.getKey(key));
      }
    }
  }
}

std::vector<std::pair<std::string, QPDFObjectHandle>> ResourceWalk::Fonts()
    const {
  std::vector<std::pair<std::string, QPDFObjectHandle>> listed;
  std::set<QPDFObjGen> read;
  for (QPDFObjectHandle resources : found_) {
    QPDFObjectHandle fonts = resources.getKey("/Font");
    if (!fonts.isDictionary() || !FirstVisit(&read, fonts)) continue;
    for (const std::string& key : fonts.getKeys()) {
      listed.emplace_back(key, fonts.getKey(key));
    }
  }
  return listed;
}

}  // namespace grpc_qparse
