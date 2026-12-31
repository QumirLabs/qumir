#pragma once

#include <qumir/ir/builder.h>

namespace NQumir {
namespace NIR {
namespace NPasses {

void BuildCfg(TFunction& function);
void BuildCfg(TModule& module);

// reverse post order
std::vector<TLabel> ComputeRPO(TFunction& function);

// Immediate dominator of each block, by block index (see TFunction::GetBlockIdx).
// -1 for the entry block and for blocks unreachable from it.
// rpo is the result of ComputeRPO(function); the CFG must be built.
std::vector<int> ComputeIdom(const TFunction& function, const std::vector<TLabel>& rpo);

} // namespace NPasses
} // namespace NIR
} // namespace NQumir