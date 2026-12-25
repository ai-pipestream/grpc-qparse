#include "call_log.h"

#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>

namespace grpc_qparse {
namespace {

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

constexpr size_t kMaxDocIdBytes = 128;
constexpr size_t kShaDigits = 12;
// A line is a few hundred bytes, so this is about a megabyte.
constexpr size_t kMaxWaitingLines = 4096;

CallLogSink& Sink() {
  static CallLogSink sink;
  return sink;
}

thread_local CallLog* current_call = nullptr;

void AddMs(std::string* line, const char* key, std::chrono::nanoseconds time) {
  char text[64];
  std::snprintf(text, sizeof(text), " %s=%.1f", key,
                std::chrono::duration<double, std::milli>(time).count());
  *line += text;
}

void AddCount(std::string* line, const char* key, uint64_t count) {
  *line += std::string(" ") + key + "=" + std::to_string(count);
}

const char* StatusName(grpc::StatusCode code) {
  switch (code) {
    case grpc::StatusCode::OK: return "OK";
    case grpc::StatusCode::CANCELLED: return "CANCELLED";
    case grpc::StatusCode::UNKNOWN: return "UNKNOWN";
    case grpc::StatusCode::INVALID_ARGUMENT: return "INVALID_ARGUMENT";
    case grpc::StatusCode::DEADLINE_EXCEEDED: return "DEADLINE_EXCEEDED";
    case grpc::StatusCode::NOT_FOUND: return "NOT_FOUND";
    case grpc::StatusCode::ALREADY_EXISTS: return "ALREADY_EXISTS";
    case grpc::StatusCode::PERMISSION_DENIED: return "PERMISSION_DENIED";
    case grpc::StatusCode::UNAUTHENTICATED: return "UNAUTHENTICATED";
    case grpc::StatusCode::RESOURCE_EXHAUSTED: return "RESOURCE_EXHAUSTED";
    case grpc::StatusCode::FAILED_PRECONDITION: return "FAILED_PRECONDITION";
    case grpc::StatusCode::ABORTED: return "ABORTED";
    case grpc::StatusCode::OUT_OF_RANGE: return "OUT_OF_RANGE";
    case grpc::StatusCode::UNIMPLEMENTED: return "UNIMPLEMENTED";
    case grpc::StatusCode::INTERNAL: return "INTERNAL";
    case grpc::StatusCode::UNAVAILABLE: return "UNAVAILABLE";
    case grpc::StatusCode::DATA_LOSS: return "DATA_LOSS";
    default: return "UNKNOWN";
  }
}

// Now, in UTC to the millisecond.
std::string Timestamp() {
  timespec now{};
  clock_gettime(CLOCK_REALTIME, &now);
  tm utc{};
  gmtime_r(&now.tv_sec, &utc);
  char date[32];
  std::strftime(date, sizeof(date), "%Y-%m-%dT%H:%M:%S", &utc);
  char text[48];
  std::snprintf(text, sizeof(text), "%s.%03ldZ", date, now.tv_nsec / 1000000);
  return text;
}

// The lines still to write, and the thread that writes them. The thread
// shares ownership and is never joined: it may be inside a write that
// nobody reads, and that must not keep the process from ending.
class LinePump {
 public:
  explicit LinePump(int fd) : fd_(fd) {}

  void Push(std::string line) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (waiting_ >= kMaxWaitingLines) {
        ++dropped_;
        return;
      }
      text_ += line;
      text_ += '\n';
      ++waiting_;
    }
    filled_.notify_one();
  }

  void Run() {
    while (true) {
      std::string text;
      {
        std::unique_lock<std::mutex> lock(mutex_);
        filled_.wait(lock, [this] { return waiting_ > 0; });
        text.swap(text_);
        waiting_ = 0;
        if (dropped_ > 0) {
          text += Timestamp() + " grpc-qparse calls_not_logged=" +
                  std::to_string(std::exchange(dropped_, 0)) + "\n";
        }
      }
      if (!Write(text)) return;
    }
  }

 private:
  // False when the descriptor can take nothing more, ever.
  bool Write(const std::string& text) {
    size_t done = 0;
    while (done < text.size()) {
      const ssize_t n = ::write(fd_, text.data() + done, text.size() - done);
      if (n > 0) {
        done += static_cast<size_t>(n);
      } else if (n < 0 && errno == EAGAIN) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
      } else if (!(n < 0 && errno == EINTR)) {
        return false;
      }
    }
    return true;
  }

  const int fd_;
  std::mutex mutex_;
  std::condition_variable filled_;
  std::string text_;
  size_t waiting_ = 0;
  uint64_t dropped_ = 0;
};

}  // namespace

std::string LogToken(const std::string& text, size_t max_bytes) {
  if (text.empty()) return "-";
  std::string out;
  const size_t size = std::min(text.size(), max_bytes);
  for (size_t i = 0; i < size; ++i) {
    const auto c = static_cast<unsigned char>(text[i]);
    if (c > 0x20 && c < 0x7f && c != '%' && c != '=' && c != '"') {
      out += text[i];
    } else {
      char hex[4];
      std::snprintf(hex, sizeof(hex), "%%%02X", c);
      out += hex;
    }
  }
  if (text.size() > max_bytes) out += "...";
  return out;
}

std::string FormatCall(const CallRecord& r, const grpc::Status& status,
                       std::chrono::nanoseconds total) {
  std::string line = "rpc=" + r.rpc + " doc_id=" + r.doc_id +
                     " pages=" + std::to_string(r.pages) +
                     " range=" + std::to_string(r.range_begin) + "-" +
                     std::to_string(r.range_end);
  AddCount(&line, "cells", r.cells);
  AddCount(&line, "shapes", r.shapes);
  AddCount(&line, "images", r.images);
  AddCount(&line, "links", r.links);
  AddCount(&line, "fields", r.fields);
  AddCount(&line, "rasters", r.rasters);
  AddCount(&line, "pixels", r.pixels);
  AddCount(&line, "decoded", r.decoded);
  AddCount(&line, "skipped", r.skipped);
  AddCount(&line, "bytes", r.bytes);
  line += " sha256=" + r.sha256;
  line += " load=" + (r.load == pdfv1::LOAD_STATUS_UNSPECIFIED
                          ? std::string("-")
                          : pdfv1::LoadStatus_Name(r.load));
  line += std::string(" status=") + StatusName(status.error_code());
  AddMs(&line, "slot_wait_ms", r.slot_wait);
  AddMs(&line, "open_ms", r.open);
  AddMs(&line, "decode_ms", r.decode);
  AddMs(&line, "decode_resources_ms", r.engine_resources);
  AddMs(&line, "decode_contents_ms", r.engine_contents);
  AddMs(&line, "raster_ms", r.raster);
  AddMs(&line, "write_ms", r.write);
  AddMs(&line, "total_ms", total);
  return line;
}

void SetCallLogSink(CallLogSink sink) { Sink() = std::move(sink); }

bool CallLogEnabledFromEnv() {
  const char* value = std::getenv("GRPC_QPARSE_LOG_CALLS");
  return value == nullptr || std::strcmp(value, "off") != 0;
}

CallLogSink DescriptorCallLog(int fd) {
  auto pump = std::make_shared<LinePump>(fd);
  std::thread([pump] { pump->Run(); }).detach();
  return [pump](const std::string& line) {
    pump->Push(Timestamp() + " grpc-qparse " + line);
  };
}

CallLogSink StderrCallLog() { return DescriptorCallLog(STDERR_FILENO); }

CallLog::CallLog(std::string rpc)
    : outer_(current_call), started_(std::chrono::steady_clock::now()) {
  record_.rpc = std::move(rpc);
  current_call = this;
}

CallLog::CallLog(std::string rpc, const pdfv1::PdfDocument& document)
    : CallLog(std::move(rpc)) {
  record_.doc_id = LogToken(document.doc_id(), kMaxDocIdBytes);
  record_.sha256 = LogToken(document.sha256().substr(0, kShaDigits), kShaDigits);
  record_.bytes = document.data().size();
}

CallLog::~CallLog() { current_call = outer_; }

grpc::Status CallLog::Finish(grpc::Status status) {
  if (const CallLogSink& sink = Sink()) {
    sink(FormatCall(record_, status,
                    std::chrono::steady_clock::now() - started_));
  }
  return status;
}

CallRecord* CallLog::Current() {
  return current_call == nullptr ? nullptr : &current_call->record_;
}

std::string CurrentCallTag() {
  const CallRecord* record = CallLog::Current();
  if (record == nullptr) return std::string();
  return " doc_id=" + record->doc_id + " sha256=" + record->sha256;
}

}  // namespace grpc_qparse
