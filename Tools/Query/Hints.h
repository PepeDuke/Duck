#pragma once
// What to say when a query finds nothing or cannot be read, so that the next
// try is the right one.
#include "Request.h"

namespace duckq {
// For a query that found nothing: names like it, text with it, or places
// outside the scope. One line each; empty when there is nothing to say.
std::vector<std::string> nearMisses(const Query &query, Index &index, const SearchOptions &options);
// For a query that could not be read, or found nothing: how to write what it
// seems to mean, as someone used to grep might have. Empty when nothing fits.
std::string writtenLikeGrep(const std::string &query);
} // namespace duckq
