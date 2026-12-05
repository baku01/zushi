#pragma once
#include <common.hpp>
#include <wad/index.hpp>

namespace lol::wad {
    // Brings a mod's .bin property files in line with the installed game's data layout.
    //
    // Riot changes that layout between patches (renamed shared .bin files, new required fields,
    // asset paths stored as 64-bit hashes instead of text), which breaks every mod built before the
    // change: the game either exits with "Missing data: 0x0" or renders the model untextured.
    // The expected layout is learned from the game's own .bin files in each WAD the mod overrides,
    // so nothing here is tied to a specific patch or champion.
    //
    // Returns the number of .bin files that were changed.
    auto repair_outdated_bins(Index& mod, Index const& game) -> std::size_t;

    // Fixes what goes missing when a skin is packaged to play as the base skin (LeagueSkins/Rose).
    //
    // Such a package ships a skin0.bin that takes the base skin's identity (championSkinName, sound
    // tags: the game treats a skin0 holding another skin's identity as a skinhack) but still loads
    // the game's own .bin of the skin it comes from, whose data was written for that skin's identity:
    //  - effect emitters filtered on the skin's name (keywordsRequired/keywordsExcluded) no longer
    //    match it, so the skin's effects vanish (Super Galaxy Rumble's E) and base effects meant to
    //    be hidden show on top of them. The filters are made to draw for the package's name, the skin's own name and the champion's
    //    other skins keeping exactly what the game draws for them (required lists are never given a
    //    second name: whether the game wants any or all of their names is unknown);
    //  - sounds the game's skin plays in two layers, the base tag's and the skin tag's, lose the
    //    base layer once the tags are merged (Odyssey Jinx's attacks). Only events the game's skin
    //    lists under both tags are restored, together with their Stop events;
    //  - effect keys only the skin's own effect map holds are played by the server for that skin
    //    number alone, so the server, which knows the player by the base skin, never plays them
    //    (Infernal Nasus's E: Nasus_E_Tar_Warning instead of Nasus_E_Warning, ground left as the
    //    base skin's). The base key the skin leaves as the base skin maps it is given the skin's
    //    effect when the two are plainly the same effect made for the skin and no data of the skin
    //    plays the skin's key itself. The skin's map is copied into the package, never changed in
    //    the game's .bin.
    // The skin a package comes from is the one its skin data names as its own (objectPath) or, when
    // it names none, the one whose game .bin it links (Radiant Serpent Sett), so nothing here is
    // tied to a champion. Returns the number of files changed.
    auto fix_rebased_skins(Index& mod, Index const& game) -> std::size_t;
}
