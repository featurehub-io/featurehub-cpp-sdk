#ifndef FEATUREHUB_SRC_CONTEXT_H_
#define FEATUREHUB_SRC_CONTEXT_H_

#include <map>
#include <string>
#include <vector>

#include "absl/status/statusor.h"
#include "openfeature/evaluation_context.h"
#include "src/strategies.h"

namespace featurehub::internal {

// An OpenFeature evaluation context as FeatureHub's attributes. An error if it
// has a value FeatureHub cannot represent.
absl::StatusOr<Attributes> MapEvaluationContext(
    const openfeature::EvaluationContext& context);

// Each attribute's values as they are sent.
std::map<std::string, std::vector<std::string>> WireAttributes(
    const Attributes& attributes);

// The canonical x-featurehub header ("" for no attributes), and its hash, the
// contextSha query parameter. Caches in front of FeatureHub key on it, so
// every SDK builds exactly the same one.
std::string ContextHeader(
    const std::map<std::string, std::vector<std::string>>& attributes);
std::string ContextSha(const std::string& header);

}  // namespace featurehub::internal

#endif  // FEATUREHUB_SRC_CONTEXT_H_
