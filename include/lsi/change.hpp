#pragma once
// One change to the index: numbered by the writers, turned into snapshots
// by the refresh thread, and replayed by the checker.

#include "lsi/types.hpp"

#include <string>

namespace lsi {

// `delete` is a C++ keyword, so the third kind is called `remove`.
enum class ChangeKind {
    add,     // on an id that already exists: behaves like `update`
    update,  // on an id that does not exist: behaves like `add`
    remove,  // on an id that does not exist: changes nothing (still gets a number)
};

struct Change {
    SequenceNumber sequence_number = 0;
    ChangeKind kind = ChangeKind::add;
    DocumentId document_id = 0;
    std::string text;  // ignored for `remove`
};

}  // namespace lsi
