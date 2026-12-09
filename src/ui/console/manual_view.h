/*
    Copyright 2026 michyprima

    This file is part of Maelle.

    Maelle is free software: you can redistribute it and/or modify it
    under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    Maelle is distributed in the hope that it will be useful, but
    WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
    General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with Maelle. If not, see <https://www.gnu.org/licenses/>.
*/

#pragma once

#include <cstdint>
#include <string>
#include <vector>

// The manual's pages, converted from the wiki by manual.py, which describes their marked-up text
struct ManualPage {
    const char *name; // The wiki page's name, which links use
    const char *text;
    const char *links; // One per line: <page>#<anchor> or a web address, a tab, then the link's label
};
extern const ManualPage manualPages[];
extern const int manualPageCount;
extern const char manualContents[]; // One per line: <page>, a tab, then its title; a section's name has no page
extern const char manualVersion[]; // The wiki commit the pages came from

// A page laid out for drawing, in 1280x720 menu units with y from the top of the page
struct ManualLayout {
    struct Text {
        float x, y, size;
        uint8_t color; // A palette index
        bool bold;
        std::string text;
        float w; // Its width, for finding a link that's touched
        int link; // The index of the link it's part of, or -1
    };
    struct Box {
        float x, y, w, h;
        uint8_t color;
    };
    std::vector<Text> texts;
    std::vector<Box> boxes;
    std::vector<std::pair<float, std::string>> headings; // Where each section starts, with its anchor
    std::vector<std::string> links; // Where each link in the text goes: <page>#<anchor>, or a web address
    float height = 0;
};
