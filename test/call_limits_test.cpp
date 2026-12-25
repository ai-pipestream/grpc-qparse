// How many Probe calls run at once, and that a call reads the request's own
// bytes: every allocation of this program goes through the operator new
// below, which remembers the largest.

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <mutex>
#include <new>
#include <sstream>
#include <string>
#include <thread>

#include <grpcpp/grpcpp.h>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.grpc.pb.h"
#include "call_log.h"
#include "call_slots.h"
#include "qparse_service_impl.h"
#include "sha256.h"

namespace pdfv1 = ai::protomolt::parse::pdf::v1;

namespace {

std::atomic<std::size_t> largest_allocation{0};

}  // namespace

void* operator new(std::size_t size) {
  std::size_t largest = largest_allocation.load();
  while (size > largest &&
         !largest_allocation.compare_exchange_weak(largest, size)) {
  }
  if (void* memory = std::malloc(size > 0 ? size : 1)) return memory;
  throw std::bad_alloc();
}
void operator delete(void* memory) noexcept { std::free(memory); }
void operator delete(void* memory, std::size_t /*size*/) noexcept {
  std::free(memory);
}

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

grpc::StatusCode Probe(grpc_qparse::QparseServiceImpl* service,
                       const std::string& data, const std::string& doc_id) {
  pdfv1::ProbeRequest request;
  request.mutable_document()->set_data(data);
  request.mutable_document()->set_doc_id(doc_id);
  pdfv1::ProbeResponse response;
  return service->Probe(nullptr, &request, &response).error_code();
}

// Keeps the Probe with doc_id "holder" at its very end, where it still has
// its slot, until Release.
class Holder {
 public:
  void Line(const std::string& line) {
    if (line.find(" doc_id=holder ") == std::string::npos) return;
    std::unique_lock<std::mutex> lock(mutex_);
    held_ = true;
    changed_.notify_all();
    changed_.wait(lock, [this] { return released_; });
  }
  void WaitUntilHeld() {
    std::unique_lock<std::mutex> lock(mutex_);
    changed_.wait(lock, [this] { return held_; });
  }
  void Release() {
    std::lock_guard<std::mutex> lock(mutex_);
    released_ = true;
    changed_.notify_all();
  }

 private:
  std::mutex mutex_;
  std::condition_variable changed_;
  bool held_ = false;
  bool released_ = false;
};

void CheckProbeCap(const std::string& hello) {
  grpc_qparse::CallLimits limits;
  limits.max_concurrent = 1;
  limits.max_probes = 1;
  limits.queue_timeout = std::chrono::seconds(1);
  grpc_qparse::QparseServiceImpl service(grpc_qparse::DocumentCacheConfig{},
                                         grpc_qparse::RenderLimits{}, limits);
  grpc::ServerBuilder builder;
  int port = 0;
  builder.AddListeningPort("127.0.0.1:0", grpc::InsecureServerCredentials(),
                           &port);
  builder.RegisterService(&service);
  const std::unique_ptr<grpc::Server> server = builder.BuildAndStart();
  auto stub = pdfv1::PdfBackendService::NewStub(
      grpc::CreateChannel("127.0.0.1:" + std::to_string(port),
                          grpc::InsecureChannelCredentials()));

  Holder holder;
  grpc_qparse::SetCallLogSink(
      [&holder](const std::string& line) { holder.Line(line); });
  grpc::StatusCode held = grpc::StatusCode::UNKNOWN;
  std::thread first([&] { held = Probe(&service, hello, "holder"); });
  holder.WaitUntilHeld();

  const auto started = std::chrono::steady_clock::now();
  Check(Probe(&service, hello, "second") ==
            grpc::StatusCode::RESOURCE_EXHAUSTED,
        "a Probe with no free slot is refused");
  Check(std::chrono::steady_clock::now() - started >=
            std::chrono::milliseconds(900),
        "the refused Probe waited out the queue timeout first");

  // The Probe in progress keeps no Parse waiting.
  grpc::ClientContext ctx;
  pdfv1::ParseRequest request;
  request.mutable_document()->set_data(hello);
  auto reader = stub->Parse(&ctx, request);
  int pages = 0;
  pdfv1::ParseResponse msg;
  while (reader->Read(&msg)) pages += msg.has_page() ? 1 : 0;
  Check(reader->Finish().ok() && pages == 1,
        "a Parse runs beside a Probe that has the only probe slot");

  holder.Release();
  first.join();
  Check(held == grpc::StatusCode::OK, "the Probe that had the slot answers");
  Check(Probe(&service, hello, "third") == grpc::StatusCode::OK,
        "a Probe runs once the slot is free");
  server->Shutdown();
  grpc_qparse::SetCallLogSink(nullptr);
}

void CheckLimitsFromEnv() {
  grpc_qparse::CallLimits limits;
  limits.max_concurrent = 3;
  Check(grpc_qparse::ProbeLimits(limits).max_concurrent == 12,
        "Probe has four slots for each of Parse and Render's by default");
  Check(grpc_qparse::ProbeLimits(limits).queue_timeout == limits.queue_timeout,
        "Probe waits as long as the others");
  setenv("GRPC_QPARSE_MAX_CONCURRENT_PROBES", "7", 1);
  Check(grpc_qparse::ProbeLimits(grpc_qparse::CallLimitsFromEnv())
                .max_concurrent == 7,
        "the number of probe slots comes from the environment");
  const unsigned by_default = 4 * grpc_qparse::DefaultMaxConcurrentCalls();
  for (const char* bad : {"0", "-1", "7 or so", ""}) {
    setenv("GRPC_QPARSE_MAX_CONCURRENT_PROBES", bad, 1);
    Check(grpc_qparse::ProbeLimits(grpc_qparse::CallLimitsFromEnv())
                  .max_concurrent == by_default,
          std::string("the default stays for \"") + bad + "\"");
  }
  unsetenv("GRPC_QPARSE_MAX_CONCURRENT_PROBES");
}

// A one-page PDF with a 32 MiB stream no page uses.
std::string LargePdf() {
  const std::string stream(std::size_t{32} << 20, 'x');
  const std::string head = "%PDF-1.7\n";
  const std::string body[] = {
      "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n",
      "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n",
      "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 9 9] >>\nendobj\n",
      "4 0 obj\n<< /Length " + std::to_string(stream.size()) +
          " >>\nstream\n" + stream + "\nendstream\nendobj\n"};
  std::string out = head;
  std::string xref = "xref\n0 5\n0000000000 65535 f \n";
  for (const std::string& object : body) {
    char entry[21];
    std::snprintf(entry, sizeof(entry), "%010zu 00000 n \n", out.size());
    xref += entry;
    out += object;
  }
  const std::string start = std::to_string(out.size());
  return out + xref + "trailer\n<< /Size 5 /Root 1 0 R >>\nstartxref\n" +
         start + "\n%%EOF\n";
}

// The largest allocation a Probe of the request makes.
std::size_t LargestInProbe(grpc_qparse::QparseServiceImpl* service,
                           const pdfv1::ProbeRequest& request) {
  pdfv1::ProbeResponse response;
  largest_allocation = 0;
  const grpc::Status status = service->Probe(nullptr, &request, &response);
  const std::size_t largest = largest_allocation;
  Check(status.ok() && response.capabilities().page_count() == 1,
        "the large PDF opens");
  return largest;
}

void CheckNoCopy() {
  grpc_qparse::QparseServiceImpl service;
  pdfv1::ProbeRequest request;
  request.mutable_document()->set_data(LargePdf());
  const std::size_t size = request.document().data().size();
  Check(LargestInProbe(&service, request) < size / 8,
        "a Probe makes no copy of the bytes it was sent");

  // Under a hash the bytes stay in the cache, so they are copied, once.
  request.mutable_document()->set_sha256(
      grpc_qparse::Sha256Hex(request.document().data()));
  Check(LargestInProbe(&service, request) >= size,
        "the first call with a hash copies the bytes into the cache");
  Check(LargestInProbe(&service, request) < size / 8,
        "the next one does not");
  request.mutable_document()->clear_data();
  Check(LargestInProbe(&service, request) < size / 8,
        "a call by hash alone reads the cached bytes");

  grpc_qparse::DocumentCacheConfig none;
  none.max_documents = 0;
  grpc_qparse::QparseServiceImpl uncached(none);
  request.mutable_document()->set_data(LargePdf());
  Check(LargestInProbe(&uncached, request) < size / 8,
        "with no cache nothing is copied for it");
}

}  // namespace

int main(int argc, char** argv) {
  if (argc != 3) {
    std::fprintf(stderr, "usage: %s <fixtures dir> <resources dir>\n", argv[0]);
    return 2;
  }
  const std::string hello = ReadFile(std::string(argv[1]) + "/hello.pdf");
  Check(!hello.empty(), "hello.pdf read");
  grpc_qparse::InitEngine(argv[2]);
  CheckProbeCap(hello);
  CheckLimitsFromEnv();
  CheckNoCopy();
  if (failures == 0) std::printf("call limits test passed\n");
  return failures == 0 ? 0 : 1;
}
