// The line each call writes to the log, read through the sink the service
// writes it to, and the thread that carries the lines to stderr.

#include <fcntl.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <grpcpp/grpcpp.h>
#include <loguru.hpp>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.h"
#include "call_log.h"
#include "parse_stream_checks.h"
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

// The lines written so far, from any thread.
class Lines {
 public:
  void Add(std::string line) {
    std::lock_guard<std::mutex> lock(mutex_);
    lines_.push_back(std::move(line));
  }
  // The lines since the last call.
  std::vector<std::string> Take() {
    std::lock_guard<std::mutex> lock(mutex_);
    return std::exchange(lines_, {});
  }

 private:
  std::mutex mutex_;
  std::vector<std::string> lines_;
};

Lines calls;
Lines errors;

void CollectError(void* /*user_data*/, const loguru::Message& message) {
  errors.Add(message.message);
}

// The value of a key on a line; empty when it has none. The line is split
// at its spaces, so a value with a space in it is not found whole.
std::string Value(const std::string& line, const std::string& key) {
  std::istringstream words(line);
  std::string word;
  std::string found;
  while (words >> word) {
    if (word.rfind(key + "=", 0) != 0) continue;
    if (!found.empty()) return "more than one";
    found = word.substr(key.size() + 1);
  }
  return found;
}

// The one line the last call wrote.
std::string OneLine(const std::string& what) {
  const std::vector<std::string> lines = calls.Take();
  Check(lines.size() == 1,
        what + " writes one line, wrote " + std::to_string(lines.size()));
  if (lines.empty()) return std::string();
  Check(lines[0].find('\n') == std::string::npos, what + " stays on one line");
  return lines[0];
}

void Expect(const std::string& line, const std::string& key,
            const std::string& value) {
  Check(Value(line, key) == value,
        key + " is " + value + " on the line: " + line);
}

std::unique_ptr<pdfv1::PdfBackendService::Stub> Dial(int port) {
  grpc::ChannelArguments args;
  args.SetMaxReceiveMessageSize(-1);  // A raster is over the 4 MiB default.
  return pdfv1::PdfBackendService::NewStub(grpc::CreateCustomChannel(
      "127.0.0.1:" + std::to_string(port), grpc::InsecureChannelCredentials(),
      args));
}

struct Parsed {
  grpc::Status status;
  uint64_t cells = 0;
};

Parsed Parse(pdfv1::PdfBackendService::Stub* stub,
             const pdfv1::ParseRequest& request) {
  Parsed out;
  grpc::ClientContext ctx;
  auto reader = stub->Parse(&ctx, request);
  pdfv1::ParseResponse msg;
  while (reader->Read(&msg)) {
    if (msg.has_page()) {
      out.cells += static_cast<uint64_t>(msg.page().text_cells_size());
    }
  }
  out.status = reader->Finish();
  return out;
}

void CheckParseLines(pdfv1::PdfBackendService::Stub* stub,
                     const std::string& frames) {
  pdfv1::ParseRequest request;
  request.mutable_document()->set_data(frames);
  request.mutable_document()->set_doc_id("test-42");
  const Parsed whole = Parse(stub, request);
  Check(whole.status.ok() && whole.cells > 0, "frames.pdf parses, with cells");
  std::string line = OneLine("a Parse");
  Check(line.find("rpc=Parse doc_id=test-42 pages=8 range=0-8 cells=" +
                  std::to_string(whole.cells) + " ") != std::string::npos,
        "a Parse says which document, which pages and how many cells: " + line);
  Expect(line, "decoded", "8");
  Expect(line, "skipped", "0");
  Expect(line, "bytes", std::to_string(frames.size()));
  Expect(line, "sha256", "-");
  Expect(line, "load", "LOAD_STATUS_OK");
  Expect(line, "status", "OK");
  Check(std::atof(Value(line, "decode_ms").c_str()) > 0.0 &&
            std::atof(Value(line, "decode_contents_ms").c_str()) > 0.0 &&
            std::atof(Value(line, "open_ms").c_str()) > 0.0,
        "a Parse says how long opening and decoding took: " + line);
  Check(std::atof(Value(line, "total_ms").c_str()) >=
            std::atof(Value(line, "decode_ms").c_str()),
        "the parts of a call are within its total: " + line);

  request.mutable_pages()->set_begin(6);
  request.mutable_pages()->set_end(50);
  Parse(stub, request);
  line = OneLine("a Parse of a range");
  Expect(line, "range", "6-8");
  Expect(line, "decoded", "2");

  // A range no document can have fails before anything is opened.
  request.mutable_pages()->set_end(6);
  Parse(stub, request);
  line = OneLine("a refused Parse");
  Expect(line, "status", "INVALID_ARGUMENT");
  Expect(line, "load", "-");
  Expect(line, "decoded", "0");
}

void CheckOtherCalls(pdfv1::PdfBackendService::Stub* stub) {
  {
    grpc::ClientContext ctx;
    pdfv1::ProbeRequest request;
    request.mutable_document()->set_data("this is no PDF");
    pdfv1::ProbeResponse response;
    Check(stub->Probe(&ctx, request, &response).ok(), "the Probe answers");
    const std::string line = OneLine("a Probe");
    Expect(line, "rpc", "Probe");
    Expect(line, "doc_id", "-");
    Expect(line, "load", "LOAD_STATUS_NOT_PDF");
    Expect(line, "status", "OK");
  }
  {
    // A cache miss: the request has a hash and no bytes.
    grpc::ClientContext ctx;
    pdfv1::ProbeRequest request;
    request.mutable_document()->set_sha256(std::string(60, 'a') + "bcde");
    pdfv1::ProbeResponse response;
    stub->Probe(&ctx, request, &response);
    const std::string line = OneLine("a Probe by hash");
    Expect(line, "sha256", std::string(12, 'a'));
    Expect(line, "bytes", "0");
    Expect(line, "load", "LOAD_STATUS_BYTES_REQUIRED");
  }
  {
    // What the caller sends can neither end the line nor add a key to it.
    grpc::ClientContext ctx;
    pdfv1::ProbeRequest request;
    request.mutable_document()->set_data("x");
    request.mutable_document()->set_doc_id("a b\nstatus=OK \"%\x01");
    request.mutable_document()->set_sha256("\n status=X");
    pdfv1::ProbeResponse response;
    stub->Probe(&ctx, request, &response);
    const std::string line = OneLine("a Probe with a hostile doc_id");
    Expect(line, "doc_id", "a%20b%0Astatus%3DOK%20%22%25%01");
    Expect(line, "sha256", "%0A%20status%3DX");
    Expect(line, "status", "OK");
  }
  Check(grpc_qparse::LogToken(std::string(200, 'x'), 128) ==
            std::string(128, 'x') + "...",
        "a long doc_id is cut");
}

void CheckRenderLine(pdfv1::PdfBackendService::Stub* stub,
                     const std::string& hello) {
  grpc::ClientContext ctx;
  pdfv1::RenderRequest request;
  request.mutable_document()->set_data(hello);
  request.mutable_document()->set_doc_id("drawn");
  request.set_dpi(72.0);
  auto reader = stub->Render(&ctx, request);
  pdfv1::RenderResponse msg;
  uint64_t pixels = 0;
  while (reader->Read(&msg)) {
    pixels += uint64_t{msg.raster().width_px()} * msg.raster().height_px();
  }
  Check(reader->Finish().ok() && pixels > 0, "hello.pdf renders");
  const std::string line = OneLine("a Render");
  Expect(line, "rpc", "Render");
  Expect(line, "doc_id", "drawn");
  Expect(line, "rasters", "1");
  Expect(line, "pixels", std::to_string(pixels));
  Check(std::atof(Value(line, "raster_ms").c_str()) > 0.0,
        "a Render says how long drawing took: " + line);
}

// A page that comes without its content is counted, and its error line says
// whose document it is.
void CheckSkippedPage(pdfv1::PdfBackendService::Stub* stub,
                      const std::string& lzw) {
  errors.Take();
  pdfv1::ParseRequest request;
  request.mutable_document()->set_data(lzw);
  request.mutable_document()->set_doc_id("bombed");
  Check(Parse(stub, request).status.ok(), "lzw.pdf parses");
  Expect(OneLine("a Parse of lzw.pdf"), "skipped", "1");
  bool named = false;
  for (const std::string& line : errors.Take()) {
    named |= line.rfind("Parse skipped page 0: ", 0) == 0 &&
             Value(line, "doc_id") == "bombed";
  }
  Check(named, "the skipped page's error line has the doc_id");

  grpc::ClientContext ctx;
  pdfv1::RenderRequest render;
  *render.mutable_document() = request.document();
  render.set_dpi(36.0);
  auto reader = stub->Render(&ctx, render);
  pdfv1::RenderResponse msg;
  while (reader->Read(&msg)) {
  }
  Check(!reader->Finish().ok(), "lzw.pdf does not render");
  Expect(OneLine("a failed Render"), "status", "INTERNAL");
  named = false;
  for (const std::string& line : errors.Take()) {
    named |= line.rfind("Render failed on page 0: ", 0) == 0 &&
             Value(line, "doc_id") == "bombed";
  }
  Check(named, "the failed Render's error line has the doc_id");
}

// With one slot and a Render that keeps it, a Parse waits, and its line says
// so.
void CheckSlotWait(const std::string& frames, const std::string& hello) {
  grpc_qparse::CallLimits limits;
  limits.max_concurrent = 1;
  limits.queue_timeout = std::chrono::seconds(1);
  grpc_qparse::QparseServiceImpl service(grpc_qparse::DocumentCacheConfig{},
                                         grpc_qparse::RenderLimits{}, limits);
  grpc::ServerBuilder builder;
  int port = 0;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(),
                           &port);
  builder.RegisterService(&service);
  const std::unique_ptr<grpc::Server> server = builder.BuildAndStart();
  auto stub = Dial(port);
  grpc::ClientContext holder_ctx;
  pdfv1::RenderRequest holder_request;
  holder_request.mutable_document()->set_data(frames);
  holder_request.set_dpi(300.0);  // Far more than the stream's window.
  auto holder = stub->Render(&holder_ctx, holder_request);
  pdfv1::RenderResponse msg;
  Check(holder->Read(&msg) && msg.has_raster(),
        "the Render that keeps the slot streams");
  pdfv1::ParseRequest request;
  request.mutable_document()->set_data(hello);
  Check(Parse(stub.get(), request).status.error_code() ==
            grpc::StatusCode::RESOURCE_EXHAUSTED,
        "a Parse with no free slot is refused");
  const std::string line = OneLine("a Parse that waited");
  Expect(line, "status", "RESOURCE_EXHAUSTED");
  Check(std::atof(Value(line, "slot_wait_ms").c_str()) >= 900.0,
        "a Parse that waited for a slot says how long: " + line);
  holder_ctx.TryCancel();
  while (holder->Read(&msg)) {
  }
  holder->Finish();
  server->Shutdown();
  Expect(OneLine("a cancelled Render"), "rpc", "Render");
}

// A stream writes a line of its own, and one for each of its requests under
// the doc_id its open gave.
void CheckStream(pdfv1::PdfBackendService::Stub* stub,
                 const std::string& hello) {
  namespace checks = parse_stream_checks;
  pdfv1::ParseStreamOpen open;
  open.set_doc_id("streamed");
  const checks::StreamRun run = checks::Run(
      stub, checks::Upload(open, hello, 1000,
                           {{hello.size(), checks::RenderMessage(1, 72.0)}}));
  Check(run.status.ok(), "the stream ends OK");
  const std::vector<std::string> lines = calls.Take();
  int parses = 0;
  int renders = 0;
  for (const std::string& line : lines) {
    const std::string rpc = Value(line, "rpc");
    if (rpc != "ParseStream.Parse" && rpc != "ParseStream.Render") continue;
    ++(rpc == "ParseStream.Parse" ? parses : renders);
    Expect(line, "doc_id", "streamed");
    Expect(line, "bytes", "0");
    Check(Value(line, "sha256").size() == 12,
          "a stream's request names the document's hash: " + line);
  }
  Check(parses == 1 && renders == 1,
        "the stream's open and its Render write a line each");
  Check(!lines.empty() && Value(lines.back(), "rpc") == "ParseStream" &&
            Value(lines.back(), "status") == "OK",
        "the stream's own line comes last");
}

// Nobody reads the descriptor: the calls go on, and once somebody does, the
// lines that were kept come out and the others are counted.
void CheckUnreadLog() {
  int ends[2];
  if (pipe(ends) != 0) {
    Check(false, "a pipe opens");
    return;
  }
  const grpc_qparse::CallLogSink sink = grpc_qparse::DescriptorCallLog(ends[1]);
  constexpr uint64_t kPushed = 20000;
  const std::string text(200, 'x');
  for (uint64_t i = 0; i < kPushed; ++i) sink(text);
  // The writer never stops trying, so the count comes with the text after
  // the one it is stuck in.
  uint64_t lines = 0;
  std::optional<uint64_t> dropped;
  std::string rest;
  char buffer[65536];
  while (!dropped.has_value()) {
    const ssize_t n = read(ends[0], buffer, sizeof(buffer));
    if (n <= 0) break;
    rest.append(buffer, static_cast<size_t>(n));
    size_t end;
    while ((end = rest.find('\n')) != std::string::npos) {
      const std::string count =
          Value(rest.substr(0, end), "calls_not_logged");
      if (count.empty()) {
        ++lines;
      } else {
        dropped = std::strtoull(count.c_str(), nullptr, 10);
      }
      rest.erase(0, end + 1);
    }
  }
  Check(dropped.value_or(0) > 0 && lines + dropped.value_or(0) == kPushed,
        "every line is written or counted: " + std::to_string(lines) + " and " +
            std::to_string(dropped.value_or(0)));
}

void CheckSwitch() {
  unsetenv("GRPC_QPARSE_LOG_CALLS");
  Check(grpc_qparse::CallLogEnabledFromEnv(), "calls are logged by default");
  setenv("GRPC_QPARSE_LOG_CALLS", "off", 1);
  Check(!grpc_qparse::CallLogEnabledFromEnv(), "off turns the lines off");
  unsetenv("GRPC_QPARSE_LOG_CALLS");
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 3) {
    std::fprintf(stderr, "usage: %s <fixtures dir> <resources dir>\n", argv[0]);
    return 2;
  }
  const std::string fixtures = argv[1];
  const std::string hello = ReadFile(fixtures + "/hello.pdf");
  const std::string frames = ReadFile(fixtures + "/frames.pdf");
  const std::string lzw = ReadFile(fixtures + "/lzw.pdf");
  Check(!hello.empty() && !frames.empty() && !lzw.empty(), "the fixtures read");

  // Low enough that lzw.pdf's bombed content stream does not decode.
  grpc_qparse::InitEngine(argv[2], uint64_t{64} << 20);
  loguru::add_callback("errors", &CollectError, nullptr,
                       loguru::Verbosity_ERROR);
  grpc_qparse::SetCallLogSink([](const std::string& line) { calls.Add(line); });
  grpc_qparse::QparseServiceImpl service;
  grpc::ServerBuilder builder;
  int port = 0;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(),
                           &port);
  builder.RegisterService(&service);
  const std::unique_ptr<grpc::Server> server = builder.BuildAndStart();
  Check(server != nullptr && port != 0, "server started");
  if (failures > 0) return 1;
  auto stub = Dial(port);

  CheckParseLines(stub.get(), frames);
  CheckOtherCalls(stub.get());
  CheckRenderLine(stub.get(), hello);
  CheckSkippedPage(stub.get(), lzw);
  CheckStream(stub.get(), hello);
  CheckSlotWait(frames, hello);
  CheckUnreadLog();
  CheckSwitch();

  server->Shutdown();
  if (failures == 0) std::printf("call log test passed\n");
  return failures == 0 ? 0 : 1;
}
