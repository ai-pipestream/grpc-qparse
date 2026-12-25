#pragma once

#include <cstddef>
#include <functional>

#include "ai/protomolt/parse/pdf/v1/pdf_backend_service.pb.h"

namespace grpc_qparse {

// The most bytes one Parse message with page items takes, by default: 4 MiB,
// the largest message a gRPC client accepts unless it is told otherwise.
inline constexpr std::size_t kPagePieceBytes = std::size_t{4} << 20;

// GRPC_QPARSE_PAGE_MESSAGE_BYTES; an unset, unparseable or zero value keeps
// kPagePieceBytes, and one below 64 KiB counts as 64 KiB.
std::size_t PagePieceBytesFromEnv();

// Hands a page's message to `send`, in several when it is over max_bytes:
// each has the page's index, and the items come in the order text cells,
// shapes, images, links, form fields, each family in its own order. A
// message is over max_bytes only when a single item is. Stops at the first
// message `send` refuses and returns false. A page under the bound, an empty
// one too, is one message. The items are moved out of *message.
bool SendPage(
    ai::protomolt::parse::pdf::v1::ParseResponse* message,
    std::size_t max_bytes,
    const std::function<bool(ai::protomolt::parse::pdf::v1::ParseResponse*)>&
        send);

}  // namespace grpc_qparse
