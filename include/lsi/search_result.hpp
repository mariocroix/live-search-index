#pragma once
// What a search returns. Kept apart from the implementations so that the
// SearchIndex interface does not depend on segments or snapshots.

#include "lsi/types.hpp"

#include <vector>

namespace lsi {

struct SearchHit {
    DocumentId document_id = 0;
    double score = 0.0;
};

struct SearchResult {
    std::vector<SearchHit> hits;
    Version version = 0;  // the version the hits were computed on
};

}  // namespace lsi
