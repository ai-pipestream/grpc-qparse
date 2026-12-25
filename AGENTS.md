# Agent rules for grpc-qparse

One of three interchangeable PDF backend services (grpc-pdfium, grpc-qparse,
grpc-poppler) implementing `PdfBackendService`, package
`ai.protomolt.parse.pdf.v1`. gRParse is the client (single target or a comma
list for consensus mode via `GRPARSE_PDF_BACKEND`).

- **The contract lives in the parser-protos repo**
  (`git.rokkon.com/ai-pipestream/parser-protos`, GitHub mirror of the same
  name). This build downloads the proto files from it at the commit pinned
  in `CMakeLists.txt` (`PDF_PROTOS_COMMIT`, per-file sha256). gRParse
  `backends/` carries identical copies. To change the contract: land the
  same bytes in parser-protos and gRParse `backends/`, then advance the pin
  and hashes here. The contract is additive only; never renumber, retype,
  or remove anything.
- **This project is NOT part of the pipestream-ai platform.** Never put the
  contract in, or take dependencies from, `/work/main/pipestream-ai` or the
  `pipestream-protos` repo. (The contract briefly lived there as a
  `pdf-backend` module; reverted 2026-09-04. Do not repeat that.)
- The engine is commit-pinned and its font resources must be initialised at
  startup (`pdf_resource<PAGE_FONT>::initialise` plus
  `resource_utils::set_resources_dir`) or decode throws `map::at`. Never
  expand a truncated engine commit hash from memory; take it from
  `git rev-parse`.
- Page geometry follows the contract frame: every cell, quad, shape, image,
  link and widget is in unrotated PDF user space shifted so the CropBox's
  lower-left corner is (0, 0), `PageInfo.page_space` is
  `PAGE_SPACE_CROP_BOX` on every page, `PageInfo.rotation_degrees` is the
  page's own or inherited `/Rotate`, and `media_box`/`crop_box` are the
  unrotated boxes as stored (absolute). gRParse's `PageFrame` maps that frame onto the rendered page. The engine
  would rotate items into display orientation and drop the angle, so pages
  are decoded through the service's own qpdf handle (`DocumentPages` in
  `src/qparse_service_impl.cpp`) with `/Rotate` held at 0 and the inherited
  boxes pinned on the page; Render hands the rotation to the rasterizer
  through the size instruction. Do not go back to the engine's document
  `decode_page`. The page inventory comes from the page dictionaries, so a
  Parse header never decodes content, and a call decodes only the pages in
  its range (checking for cancellation between pages).
  `test/fixtures/frames.pdf` (`make_frames_pdf.py`) pins all of this.
- The content-addressed handshake (`PdfDocument.sha256`) is served by an
  in-memory LRU byte cache in the server process
  (`src/document_cache.{h,cpp}`), shared by Probe, Parse and Render through
  the one `ResolveDocumentBytes` path in `src/qparse_service_impl.cpp`.
  Bounds: `GRPC_QPARSE_CACHE_MAX_DOCUMENTS` (default 8),
  `GRPC_QPARSE_CACHE_MAX_BYTES` (default 2 GiB). SHA-256 is the
  self-contained `src/sha256.cpp` on purpose: gRPC links its vendored
  BoringSSL statically, and adding a second crypto library risks duplicate
  symbol definitions.
- Memory bounds: `src/call_slots.{h,cpp}` caps concurrent Parse and Render
  calls (`GRPC_QPARSE_MAX_CONCURRENT_CALLS`, default max(2, cores / 2);
  `GRPC_QPARSE_QUEUE_TIMEOUT_S`, default 300, then RESOURCE_EXHAUSTED).
  `GRPC_QPARSE_MAX_DECODED_STREAM_BYTES` bounds every qpdf decoder that can
  inflate: Flate and RunLength through qpdf's own limits, DCT through
  jpeglib's, and LZW through the replacement filter in
  `src/lzw_filter.{h,cpp}` (qpdf's has no limit). `test/fixtures/bomb.pdf`
  and `lzw.pdf` pin these.
- A call opens its document once (`DocumentPages`). Do not add the engine's
  document decoder (`pdf_decoder<DOCUMENT>`) back: it opens the file a
  second time, and it runs `std::regex` over the whole XMP packet, which
  overflows the stack on a long run of blanks.
- Nothing damaged or left out goes out as a whole document. The call's
  qpdf handle (`DocumentPages`) is where the service learns of it, since
  the engine only logs: qpdf's warnings are read after the open and after
  each page's decode and ride in the `Parse` trailer (`AddQpdfWarnings`);
  the page tree's `/Count` is checked against the pages found;
  `UndecodableContent` asks qpdf to decode a page's content streams before
  the engine does (Parse warns on the page, Render fails it); an image
  over the pixel budget is swapped for a one-pixel stand-in so it is never
  decoded, and a page that draws it fails `RESOURCE_EXHAUSTED`
  (`OversizedImages`, `DrawnOversizedImage`). Do not go back to removing
  the image and rendering the page without it. `DocMeta` is filled from
  the same handle (`FillDocMeta`).
- Links, form fields and the outline are read from qpdf into proto
  messages (`src/qpdf_readers.*`), never from the engine's JSON. What the
  contract cannot carry is counted in a warning, not dropped. The outline
  is walked by hand: qpdf's outline helper cuts at level 50 silently.
- The engine's cells, shapes and images are read from its own types
  (`src/engine_items.h`). Do not go back to its JSON (`decoder->get`): it
  writes every character of the page, and a field missing from it is only
  seen at run time. After an engine bump, run `qparse_engine_items_test`
  and the contract test.
- Every message leaves through `Send`, which makes its strings valid
  UTF-8 (`src/valid_utf8.*`; the file is not called `utf8.h` because the
  engine includes utfcpp's header of that name). Do not call
  `writer->Write` directly. Font names in `FontRef` are the document's
  bytes (`FontFacts::written_name`), not the engine's U+FFFD form.
- `TakePageWarnings` drops qpdf's type warning about a font program
  stream, which the engine provokes on every embedded font. It matches
  on qpdf's wording and object description; if a qpdf bump changes
  either, the warnings come back and the contract test fails. Keep the
  filter that narrow.
- `getAllPages()` writes a Letter `/MediaBox` into a page that has none,
  so `PagesWithoutMediaBox` walks the tree before it is called.
- `ParseStream` (bidi) lives in `src/parse_stream_session.*`: the session
  assembles the chunked upload once and serves the open, `ParsePages` and
  `RenderPages` through the same `ParseTo`/`RenderTo` bodies as `Parse` and
  `Render` (the unary RPCs wrap their `ServerWriter` in a `MessageSink`), on
  the stream's bytes, up to three requests of one stream at once, each
  holding a call slot like a unary call. Uploads are capped at 2 GiB; a
  verified upload goes into the document cache.
- Default port is 50070 (`GRPC_QPARSE_PORT` overrides), the fleet-registered
  assignment in the workspace table; the backend fleet used to collide with
  gRParse/grPOIc/grpc-libreoffice on 50051-50053.
- `GetServiceInfo` reports the same `backend_name`/`engine_version` strings
  Probe reports, a `build_version` stamped at compile time
  (`-DGRPC_QPARSE_BUILD_VERSION`, git describe in a checkout, `dev`
  fallback), and the family `UiInfo` block (`/ui/qparse`; no web UI yet,
  the field exists so the demo shell tab can appear when one lands).
- The Dockerfile is multi-stage: the build stage (Debian trixie
  toolchain) compiles and runs ctest as the image gate; the runtime is the
  hardened `dhi.io/debian-base:trixie-debian13` base (glibc only, no
  package manager, no ldconfig, uid 65532) carrying the binary, the engine
  font resources under `/usr/local/share/grpc-qparse/pdf_resources` (with
  the pinned Liberation fallback faces in `fonts/fallback`, which the
  rasterizer needs for every non-embedded font because the base has no
  system fonts; the render test checks for real glyph ink), and
  the staged shared-library closure (`scripts/stage-runtime-libs.sh`)
  under `/usr/local/lib` on `LD_LIBRARY_PATH`, plus `LICENSE`, `NOTICE`
  and each redistributed component's license text under
  `/usr/local/share/doc/grpc-qparse` (`scripts/collect-notices.sh`, which
  fails the build when a listed file is missing; a new dependency needs a
  line there and in `NOTICE`). The build stage must stay on
  a glibc no newer than the runtime base's (2.41); a build on ubuntu 26.04
  produces a binary the base cannot load. `GRPC_QPARSE_RUNTIME_IMAGE`
  swaps the base. Published as a linux/amd64 + linux/arm64 manifest list,
  each leg built and smoke-tested natively on its own architecture; the
  arm64 leg runs on GitHub's hosted `ubuntu-24.04-arm` runner. `scripts/smoke-test.sh IMAGE`
  is the boot gate (closure, boot to listening under the hardened flags,
  uid); `ci.yml` runs the image build then the smoke test, and
  `.github/workflows/publish.yml` builds each platform leg, pushes it by
  digest only, boot-proofs the pushed digest, and only then assembles the
  passing digests into
  `docker.io/pipestreamai/grpc-qparse:latest` on every push to main (plus
  a `:<version>` tag on manual dispatch) with the
  `DOCKER_USER`/`DOCKER_TOKEN` org secrets, passing the dispatch version,
  or the commit sha on a push, as the `GRPC_QPARSE_BUILD_VERSION` build arg
  so the image reports which build it is. `ci.yml` and `publish.yml` both
  run with a read-only `contents` token.
- Supply-chain pins: every workflow action is pinned to the commit its
  release tag names (the tag in a trailing comment), every Dockerfile base
  (the `# syntax` frontend, the build stage, the runtime default) to its
  manifest-list digest beside the tag, and the shallow gRPC clone is
  checked against the commit `v1.83.1` named at configure time. Bump a
  tag and its pin together.

## Pull requests, reviews and merges

- A draft is work in progress. No CI builds it, because every build here compiles gRPC first.
- Every pull request shows its receipts: the tests its author wrote for it, and
  the run in which they passed. A reviewer's `PASS` means that the reviewer
  checked that those tests really exercise the function and its edge cases.
- A pull request with green checks, two real reviews and no open finding goes
  straight into main, and main is merged into `develop` afterwards. It gets the
  whole CI. It needs no new run when its last one is recent and main has hardly
  changed since.
- `develop`, which is based on main, is for changes that need testing together.
- A pull request that is ready is merged into one of the two. Whoever merges it
  closes its issues, with what proves them done. What is found on the way is
  fixed in the same pull request, not put into a follow-up issue.
- The long CI does not run on the way into `develop`. `scripts/ci-plan.sh` lists what runs
  when. Run the tests on your own machine before you call a pull request ready.
- The merged version on `develop` gets two to three review passes, by how
  complex it is, from different reviewers who did not write it. They are posted
  on the pull request from `develop` to main. It is merged with two `PASS`
  verdicts at its head, no unresolved `BLOCK`, and green checks. If main has
  something that `develop` lacks, it is merged into `develop` first. Afterwards
  `develop` is brought up to main.
- Dependency bumps keep the rule that gRParse's `AGENTS.md` gives for them.
- A pull request that breaks `develop` is reverted there, and the rest goes on
  without it.
- Nothing is pushed to main. An urgent fix is a pull request like any other.
- A reviewer may fix a draft, and says so in a comment on it before starting.
- A `BLOCK` means a problem in the code, and the reviewer names it: the file
  and the behaviour that is wrong. CI that has not finished, a reviewer
  standing aside or recusing, and a conflict are not a `BLOCK`.
- A new commit alone does not resolve a `BLOCK`. Its reviewer withdraws it
  with a later `PASS`, or a reviewer of the new head says in the `PASS` that
  the finding is fixed.
- No test is removed or weakened to make any of this pass.
- No script checks these rules in this repository yet. They come before any
  other line in it about pushing to `main` or merging it, here or on Forgejo.
