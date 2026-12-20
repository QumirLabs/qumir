#pragma once

#include <qumir/ir/builder.h>

namespace NQumir {
namespace NIR {
namespace NPasses {

// Promotes locals whose address is not taken to SSA values: phis at the iterated dominance
// frontiers of the stores (Cytron et al. 1991), semi-pruned, then trivial and dead phis removed.
void PromoteLocalsToSSA(TFunction& function, TModule& module);
void PromoteLocalsToSSA(TModule& module);

} // namespace NPasses
} // namespace NIR
} // namespace NQumir
