#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>

#include <grpcpp/grpcpp.h>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_types.pb.h"

namespace grpc_qparse {

// What one call did, for its line in the log.
struct CallRecord {
  std::string rpc;
  // As they go on the line: one token each, "-" when the request has none.
  std::string doc_id = "-";
  std::string sha256 = "-";
  // The document's bytes in the request; 0 for a call that names a cached
  // document, and for a request of a ParseStream, whose upload came before.
  uint64_t bytes = 0;
  // The typed load verdict; LOAD_STATUS_UNSPECIFIED when the call ended
  // before the document was opened.
  ai::protomolt::parse::pdf::v1::LoadStatus load =
      ai::protomolt::parse::pdf::v1::LOAD_STATUS_UNSPECIFIED;
  int pages = 0;
  // The pages the call covers, zero-based and half-open.
  int range_begin = 0;
  int range_end = 0;
  uint64_t decoded = 0;
  uint64_t skipped = 0;
  uint64_t cells = 0;
  uint64_t shapes = 0;
  uint64_t images = 0;
  uint64_t links = 0;
  uint64_t fields = 0;
  uint64_t rasters = 0;
  uint64_t pixels = 0;
  // Where the time went. The engine's two parts are within decode.
  std::chrono::nanoseconds slot_wait{0};
  std::chrono::nanoseconds open{0};
  std::chrono::nanoseconds decode{0};
  std::chrono::nanoseconds engine_resources{0};
  std::chrono::nanoseconds engine_contents{0};
  std::chrono::nanoseconds raster{0};
  std::chrono::nanoseconds write{0};
};

// Adds the time it lives to *total.
class Stopwatch {
 public:
  explicit Stopwatch(std::chrono::nanoseconds* total)
      : total_(total), started_(std::chrono::steady_clock::now()) {}
  Stopwatch(const Stopwatch&) = delete;
  Stopwatch& operator=(const Stopwatch&) = delete;
  ~Stopwatch() { *total_ += std::chrono::steady_clock::now() - started_; }

 private:
  std::chrono::nanoseconds* total_;
  std::chrono::steady_clock::time_point started_;
};

// A caller's string as one token of a log line: at most max_bytes of it,
// with every byte that is not visible ASCII, and '%', '=' and '"', written
// as %XX. An empty string is "-". A caller can so neither break the line
// nor add a key to it.
std::string LogToken(const std::string& text, size_t max_bytes);

// The call's line, without a line break.
std::string FormatCall(const CallRecord& record, const grpc::Status& status,
                       std::chrono::nanoseconds total);

// Where the lines go. An empty sink, the state a process starts in, writes
// none; the service's main sets StderrCallLog. Set it before the first
// call: calls read it without a lock. The sink is called from the calls'
// own threads.
using CallLogSink = std::function<void(const std::string& line)>;
void SetCallLogSink(CallLogSink sink);

// False when GRPC_QPARSE_LOG_CALLS is "off".
bool CallLogEnabledFromEnv();

// A sink that writes each line to stderr with the time, from a thread of its
// own. A call never waits for whoever reads stderr: past a bounded number of
// lines still to write, further ones are dropped and counted, and the count
// is written once there is room.
CallLogSink StderrCallLog();
// The same to any file descriptor, which the sink does not close.
CallLogSink DescriptorCallLog(int fd);

// One call's record while the call runs. It is the current call of its
// thread, so code below it can name the call it works for (CurrentCallTag).
class CallLog {
 public:
  CallLog(std::string rpc,
          const ai::protomolt::parse::pdf::v1::PdfDocument& document);
  explicit CallLog(std::string rpc);
  CallLog(const CallLog&) = delete;
  CallLog& operator=(const CallLog&) = delete;
  ~CallLog();

  CallRecord& record() { return record_; }

  // Writes the call's line and hands the status back.
  grpc::Status Finish(grpc::Status status);

  // The record of the thread's current call; null outside of one.
  static CallRecord* Current();

 private:
  CallRecord record_;
  CallLog* outer_;
  std::chrono::steady_clock::time_point started_;
};

// " doc_id=... sha256=..." of the thread's current call, to end an error
// line with; empty outside of a call.
std::string CurrentCallTag();

}  // namespace grpc_qparse
