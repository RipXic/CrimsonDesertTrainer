// Ported from Trinity (MIT License, Copyright (c) 2026 XeTrinityz; vTweak by ReXooGen/Lian).
// https://github.com/XeTrinityz/Trinity - see ref\trinity\LICENSE. Edited for Crimson Bridge by
// tools\port_sources.py: includes route through trinity_glue.h, teleport hotkey removed.
#pragma once

namespace trinity::game
{
    // Resolves an internal engine item key (e.g. "Bayur_Fabric_Armor") to its
    // official in-game localized display name (e.g. "The Faceless's Cloth Armor").
    // Returns nullptr if no custom mapping exists.
    const char* ResolveItemDisplayName(const char* key);
}
