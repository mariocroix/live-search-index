#pragma once
// Basic types shared by the whole project.

#include <cstdint>
#include <string>

namespace lsi {

// Chosen by the caller of addDocument / updateDocument / deleteDocument.
using DocumentId = std::uint64_t;

// A document as the caller gives it to the index.
struct Document {
    DocumentId id = 0;
    std::string text;
};

}  // namespace lsi
