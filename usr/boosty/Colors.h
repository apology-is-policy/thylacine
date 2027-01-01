// The colours of the window. They are the desktop's: Halcyon tells every program that it hosts the roles of the theme in force.
#pragma once

#include <stdint.h>
#include <string_view>

namespace Boosty {

using Color = uint32_t; // 0xAARRGGBB

struct Colors {
    Color ground { 0xFF0B0D0E }; // the address line and the open tab
    Color lifted { 0xFF080A0B }; // the line of tabs
    Color field { 0xFF121516 };
    Color line { 0xFF292D2B };
    Color ink { 0xFFF2F3EF };
    Color quiet { 0xFFAFB4B0 }; // the other tabs, and signs
    Color dim { 0xFF737A76 }; // tabs that sleep, and what is beside the site in an address
    Color off { 0xFF454B48 }; // a sign that does nothing now
    Color accent { 0xFFC7B98B };
    Color secure { 0xFF819B85 };
    Color warning { 0xFFC08A6B };
    Color selection { 0xFF484438 };

    // Lines of "role=RRGGBB" as in HALCYON_PALETTE. A line that says nothing known is passed over, and what is not said stays as above.
    static Colors from(std::string_view palette);
};

} // namespace Boosty
