#pragma once

#include <qumir/ir/builder.h>

namespace NQumir {
namespace NIR {
namespace NPasses {

enum class ESsaConstruction {
    // Implements the sealed-block algorithm from Braun et al., "Simple and
    // Efficient Construction of Static Single Assignment Form":
    // https://c9x.me/compile/bib/braun13cc.pdf
    Braun,
    // Cytron et al. 1991: phis at the iterated dominance frontiers of the stores.
    Cytron,
};

// Cytron: Braun's look-ups cost locals x blocks on wide kernels (QumirLabs/qumirdb#1172).
inline constexpr ESsaConstruction DefaultSsaConstruction = ESsaConstruction::Cytron;

void PromoteLocalsToSSA(TFunction& function, TModule& module, ESsaConstruction construction = DefaultSsaConstruction);
void PromoteLocalsToSSA(TModule& module, ESsaConstruction construction = DefaultSsaConstruction);

} // namespace NPasses
} // namespace NIR
} // namespace NQumir
