#pragma once
// Basic types shared by the whole project.

#include <cstdint>
#include <string>

namespace lsi {

// Chosen by the caller of addDocument / updateDocument / deleteDocument.
using DocumentId = std::uint64_t;

// Every change gets the next sequence number: 1, 2, 3, ...
using SequenceNumber = std::uint64_t;

// A snapshot's version is the sequence number of the LAST change it
// contains: version V = "all changes 1..V, none after". The empty index is
// version 0. Same type as SequenceNumber, different meaning.
using Version = SequenceNumber;

// A document as the caller gives it to the index.
struct Document {
    DocumentId id = 0;
    std::string text;
};

}  // namespace lsi
