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

// The manual's screens: a contents list, and pages drawn with the menu font that scroll with the D-pad, the right
// stick or a touch, built into the app from the wiki by manual.py

#include <algorithm>
#include <cmath>
#include <cstring>

#include "console_ui.h"
#include "manual_view.h"

#define SCALEH(x, h) (((x) * (h)) / 720)
#define SCALE(x) SCALEH(x, menuHeight)

// Where pages are drawn, between the title's line and the actions' line
static const float PAGE_LEFT = 90, PAGE_WIDTH = 1100, PAGE_TOP = 108, PAGE_BOTTOM = 636;
static const float BODY_SIZE = 30, BODY_STEP = 40, TABLE_SIZE = 27, TABLE_STEP = 36;

// Inline marks in a page's text, as manual.py writes them
enum { MARK_BOLD = 1, MARK_UNBOLD, MARK_CODE, MARK_UNCODE, MARK_LINK, MARK_UNLINK, MARK_LABEL };

namespace {
    // A word, in pieces where its look changes
    struct Piece {
        std::string text;
        uint8_t color;
        bool bold;
        float width;
        int link;
    };
    struct Word {
        std::vector<Piece> pieces;
        float width = 0;
    };

    std::vector<std::string> split(const std::string &text, char separator) {
        std::vector<std::string> parts;
        size_t start = 0, end;
        while ((end = text.find(separator, start)) != std::string::npos) {
            parts.push_back(text.substr(start, end - start));
            start = end + 1;
        }
        parts.push_back(text.substr(start));
        return parts;
    }

    std::string plainText(const std::string &text) {
        // Text without its marks or link targets, as it's shown
        std::string plain;
        bool target = false;
        for (char c : text) {
            if (c == MARK_LINK) target = true;
            else if (c == MARK_LABEL) target = false;
            else if ((c < MARK_BOLD || c > MARK_LABEL) && !target) plain += c;
        }
        return plain;
    }

    const ManualPage *findPage(const std::string &name) {
        for (int i = 0; i < manualPageCount; i++)
            if (name == manualPages[i].name) return &manualPages[i];
        return nullptr;
    }

    std::string pageTitle(const std::string &name) {
        // The title the contents give a page, or its name with spaces
        for (const std::string &line : split(manualContents, '\n')) {
            size_t tab = line.find('\t');
            if (tab != std::string::npos && line.substr(0, tab) == name) return line.substr(tab + 1);
        }
        std::string title = name;
        std::replace(title.begin(), title.end(), '-', ' ');
        return title;
    }
}

float ConsoleUI::manualFlow(ManualLayout &out, const std::string &text, float x, float width, float y, float size,
        float step, uint8_t color, bool bold) {
    // Break text into words, each in pieces where bold, code or a link starts or ends
    // A link's target comes first, up to its label, and is kept for when the link is touched
    std::vector<Word> words(1);
    bool isBold = bold, code = false, target = false;
    int link = -1;
    std::string piece;
    auto endPiece = [&]() {
        if (piece.empty()) return;
        float w = stringWidth(piece) * size / 48;
        words.back().pieces.push_back({ piece, uint8_t(link >= 0 ? 5 : code ? 6 : color), isBold, w, link });
        words.back().width += w;
        piece.clear();
    };
    for (char c : text) {
        if (target && c != MARK_LABEL) {
            out.links.back() += c;
        }
        else if (c >= MARK_BOLD && c <= MARK_LABEL) {
            endPiece();
            if (c == MARK_BOLD || c == MARK_UNBOLD) {
                isBold = bold || c == MARK_BOLD;
            }
            else if (c == MARK_CODE || c == MARK_UNCODE) {
                code = c == MARK_CODE;
            }
            else if (c == MARK_LINK) {
                link = out.links.size();
                out.links.emplace_back();
                target = true;
            }
            else if (c == MARK_LABEL) {
                target = false;
            }
            else {
                link = -1;
            }
        }
        else if (c == ' ') {
            endPiece();
            if (!words.back().pieces.empty()) words.emplace_back();
        }
        else {
            piece += c;
        }
    }
    endPiece();

    // Place the words on lines that fit the width, with a word too wide for a line on its own
    const float space = stringWidth(" ") * size / 48;
    float lineX = 0;
    bool any = false;
    for (const Word &word : words) {
        if (word.pieces.empty()) continue;
        if (any && lineX + space + word.width > width) {
            y += step;
            lineX = 0;
        }
        else if (any) {
            lineX += space;
        }
        for (const Piece &p : word.pieces) {
            out.texts.push_back({ x + lineX, y, size, p.color, p.bold, p.text, p.width, p.link });
            lineX += p.width;
        }
        any = true;
    }
    return y + step;
}

void ConsoleUI::manualLayout(const ManualPage &page, ManualLayout &out) {
    // Lay out the page's blocks one under the other, with room after each
    std::vector<std::string> lines = split(page.text, '\n');
    float y = 0;
    for (size_t i = 0; i < lines.size(); i++) {
        const std::string &line = lines[i];
        if (line.empty()) continue;
        char kind = line[0];
        std::string rest = line.substr(1);

        if (kind >= '1' && kind <= '3') {
            // Headings, with a line under the larger ones; a page's own title is already at the top
            size_t tab = rest.find('\t');
            std::string anchor = rest.substr(0, tab), text = rest.substr(tab + 1);
            if (kind == '1') continue;
            float size = (kind == '2') ? 38 : 33;
            if (y > 0) y += (kind == '2') ? 22 : 12;
            out.headings.push_back({ y, anchor });
            y = manualFlow(out, text, PAGE_LEFT, PAGE_WIDTH, y, size, size + 10, 1, true);
            if (kind == '2') {
                out.boxes.push_back({ PAGE_LEFT, y - 4, PAGE_WIDTH, 2, 2 });
                y += 8;
            }
            y += 4;
        }
        else if (kind == 'P') {
            y = manualFlow(out, rest, PAGE_LEFT, PAGE_WIDTH, y, BODY_SIZE, BODY_STEP, 1, false) + 12;
        }
        else if (kind == 'N') {
            // Notes in a box with a bar down its side
            float top = y;
            y = manualFlow(out, rest, PAGE_LEFT + 30, PAGE_WIDTH - 48, y + 10, BODY_SIZE, BODY_STEP, 1, false) + 6;
            out.boxes.push_back({ PAGE_LEFT, top, PAGE_WIDTH, y - top, 3 });
            out.boxes.push_back({ PAGE_LEFT, top, 6, y - top, 5 });
            y += 16;
        }
        else if (kind == 'L') {
            // List items, each level further in, with the text hanging after its bullet or number
            size_t tab = rest.find('\t');
            int depth = rest[0] - '0';
            std::string marker = rest.substr(1, tab - 1);
            float x = PAGE_LEFT + 12 + depth * 40;
            float indent = std::max(30.0f, stringWidth(marker + " ") * BODY_SIZE / 48 + 4);
            out.texts.push_back({ x, y, BODY_SIZE, uint8_t(depth ? 6 : 1), false, marker, 0, -1 });
            y = manualFlow(out, rest.substr(tab + 1), x + indent, PAGE_WIDTH - (x + indent - PAGE_LEFT), y,
                BODY_SIZE, BODY_STEP, 1, false) + 4;
            if (i + 1 >= lines.size() || lines[i + 1][0] != 'L') y += 8;
        }
        else if (kind == 'C') {
            // Code, a line at a time, in the code color
            out.boxes.push_back({ PAGE_LEFT, y - 4, PAGE_WIDTH, TABLE_STEP + 4, 3 });
            y = manualFlow(out, rest.empty() ? " " : rest, PAGE_LEFT + 16, PAGE_WIDTH - 32, y, TABLE_SIZE,
                TABLE_STEP, 6, false);
            if (i + 1 >= lines.size() || lines[i + 1][0] != 'C') y += 16;
        }
        else if (kind == '-') {
            out.boxes.push_back({ PAGE_LEFT, y + 8, PAGE_WIDTH, 2, 2 });
            y += 28;
        }
        else if (kind == 'T') {
            // A table: its header row and the rows after it
            std::vector<std::vector<std::string>> rows = { split(rest, '\t') };
            while (i + 1 < lines.size() && !lines[i + 1].empty() && lines[i + 1][0] == 'R')
                rows.push_back(split(lines[++i].substr(1), '\t'));
            size_t columns = rows[0].size();
            for (auto &row : rows) row.resize(columns);

            // Give each column the width its longest cell wants, and if they don't all fit, share out what's left
            // after the narrow ones between the others by how much they want
            const float pad = 24;
            std::vector<float> want(columns, 0), widths(columns);
            for (auto &row : rows) {
                for (size_t c = 0; c < columns; c++) {
                    want[c] = std::max(want[c], stringWidth(plainText(row[c])) * TABLE_SIZE / 48 + pad);
                }
            }
            float total = 0;
            for (float w : want) total += w;
            if (total <= PAGE_WIDTH) {
                widths = want;
                widths.back() += PAGE_WIDTH - total;
            }
            else {
                float room = PAGE_WIDTH, fair = PAGE_WIDTH / columns, wide = 0;
                for (size_t c = 0; c < columns; c++) {
                    if (want[c] <= fair) room -= (widths[c] = want[c]);
                    else wide += want[c];
                }
                for (size_t c = 0; c < columns; c++)
                    if (want[c] > fair) widths[c] = room * want[c] / wide;
            }

            // Draw the rows with a line under each, the header's in the gray of headers
            for (size_t r = 0; r < rows.size(); r++) {
                float x = PAGE_LEFT, bottom = y;
                for (size_t c = 0; c < columns; c++) {
                    bottom = std::max(bottom, manualFlow(out, rows[r][c], x + 8, widths[c] - pad, y + 6, TABLE_SIZE,
                        TABLE_STEP, r ? 1 : 6, r == 0));
                    x += widths[c];
                }
                y = bottom + 8;
                out.boxes.push_back({ PAGE_LEFT, y - 2, PAGE_WIDTH, 2, 2 });
            }
            y += 18;
        }
    }
    out.height = y;
}

void ConsoleUI::manualPage(const std::string &target) {
    // Find the page and the section a link points to
    size_t hash = target.find('#');
    std::string name = target.substr(0, hash), anchor = (hash == std::string::npos) ? "" : target.substr(hash + 1);
    const ManualPage *page = findPage(name);
    if (!page) return;
    std::string title = pageTitle(name);
    ManualLayout layout;
    manualLayout(*page, layout);

    // List the page's links, the ones to other pages first
    std::vector<MenuItem> linkItems;
    std::vector<std::string> linkTargets;
    for (int web = 0; web < 2; web++) {
        for (const std::string &line : split(page->links, '\n')) {
            size_t tab = line.find('\t');
            if (tab == std::string::npos) continue;
            std::string to = line.substr(0, tab), label = line.substr(tab + 1);
            bool isWeb = !findPage(to.substr(0, to.find('#')));
            if (isWeb != bool(web)) continue;
            linkItems.push_back(MenuItem(label, isWeb ? to : pageTitle(to.substr(0, to.find('#')))));
            linkTargets.push_back(to);
        }
    }

    // Lay out the actions, with L and R for sections only if there are some to move between
    std::string actionSections = layout.headings.size() > 1 ? "\x84\x85 Sections     " : "";
    std::string actionX = linkItems.empty() ? "" : "\x82 Links     ";
    std::string actionB = "\x81 Back";
    int boundsB = 1218 - stringWidth(actionB) * 34 / 48;
    int boundsX = boundsB - stringWidth(actionX) * 34 / 48;

    // Start at the section linked to, if any
    const float view = PAGE_BOTTOM - PAGE_TOP;
    float maxScroll = std::max(0.0f, layout.height - view + 16);
    float scroll = 0;
    for (auto &heading : layout.headings)
        if (!anchor.empty() && heading.second == anchor) scroll = std::min(maxScroll, heading.first);

    // Follow a link: another page opens over this one, a section of this page scrolls to it, and a web address,
    // which there's no browser for, is shown
    std::string follow;
    auto followLink = [&](const std::string &to) {
        size_t toHash = to.find('#');
        std::string toName = to.substr(0, toHash);
        if (!findPage(toName)) {
            message("Web Link", wrapText("This link goes to a web page:\n" + to));
        }
        else if (toName == name && toHash != std::string::npos) {
            for (auto &heading : layout.headings)
                if (heading.second == to.substr(toHash + 1)) scroll = std::min(maxScroll, heading.first);
        }
        else {
            manualPage(to);
        }
    };

    bool touchStarted = false, touchScroll = false;
    MenuTouch touchStart(false, 0, 0);
    float touchScrollStart = 0;
    int linkIndex = 0;

    while (true) {
        // Draw the page's boxes and text where they're on screen, then cover what spills past the lines
        startFrame(palette[0]);
        for (const ManualLayout::Box &box : layout.boxes) {
            float y = PAGE_TOP + box.y - scroll;
            if (y + box.h < 90 || y > 646) continue;
            drawRectangle(SCALE(box.x), SCALE(y), SCALE(box.w), std::max<float>(SCALE(box.h), 1), palette[box.color]);
        }
        for (const ManualLayout::Text &text : layout.texts) {
            float y = PAGE_TOP + text.y - scroll;
            if (y + text.size < 90 || y > 646) continue;
            drawString(text.text, SCALE(text.x), SCALE(y), SCALE(text.size), palette[text.color]);
            if (text.bold) drawString(text.text, SCALE(text.x + 1), SCALE(y), SCALE(text.size), palette[text.color]);
        }
        drawRectangle(0, -float(menuTop), uiWidth, menuTop + SCALE(96), palette[0]);
        drawRectangle(0, SCALE(646), uiWidth, uiHeight, palette[0]);

        // Draw the title, the lines, the actions and where the view is in the page
        drawString(title, SCALE(72), SCALE(30), SCALE(42), palette[1]);
        drawRectangle(SCALE(30), SCALE(88), SCALE(1220), lineHeight, palette[1]);
        drawRectangle(SCALE(30), SCALE(648), SCALE(1220), lineHeight, palette[1]);
        drawString(actionSections + actionX + actionB, SCALE(1218), SCALE(667), SCALE(34), palette[1], true);
        if (maxScroll > 0) {
            float track = PAGE_BOTTOM - PAGE_TOP, thumb = std::max(40.0f, track * view / layout.height);
            drawRectangle(SCALE(1226), SCALE(PAGE_TOP), SCALE(6), SCALE(track), palette[2]);
            drawRectangle(SCALE(1226), SCALE(PAGE_TOP + (track - thumb) * scroll / maxScroll), SCALE(6), SCALE(thumb),
                palette[4]);
        }

        // Scroll with the D-pad or the right stick, faster the further the stick is pushed
        uint32_t pressed = getInputPress();
        uint32_t held = getInputHeld();
        if (held & defaultKeys[INPUT_UP]) scroll -= 14;
        if (held & defaultKeys[INPUT_DOWN]) scroll += 14;
        float sx, sy;
        getInputStick(sx, sy);
        if (fabsf(sy) > 0.15f) scroll -= 28 * (sy - (sy > 0 ? 0.15f : -0.15f)) / 0.85f;

        // Jump between sections with L and R
        if ((pressed & defaultKeys[INPUT_L]) && !layout.headings.empty()) {
            float to = 0;
            for (auto &heading : layout.headings)
                if (heading.first < scroll - 1) to = heading.first;
            scroll = to;
        }
        if ((pressed & defaultKeys[INPUT_R]) && !layout.headings.empty()) {
            for (auto &heading : layout.headings) {
                if (heading.first > scroll + 1) {
                    scroll = heading.first;
                    break;
                }
            }
        }

        // Scroll with a touch dragged up or down, and take taps on the actions
        bool back = pressed & defaultKeys[INPUT_B];
        bool links = (pressed & defaultKeys[INPUT_X]) && !linkItems.empty();
        MenuTouch touch = getInputTouch();
        if (touch.pressed) {
            if (!touchStarted) {
                touchStart = touch;
                touchStarted = true;
                touchScroll = false;
                touchScrollStart = scroll;
            }
            if (fabsf(touch.y - touchStart.y) > 25 || fabsf(touch.x - touchStart.x) > 25)
                touchScroll = true;
            if (touchScroll)
                scroll = touchScrollStart + (touchStart.y - touch.y);
        }
        else if (touchStarted) {
            if (!touchScroll && touchStart.y >= 650) {
                if (touchStart.x >= boundsB) back = true;
                else if (touchStart.x >= boundsX && !linkItems.empty()) links = true;
            }
            else if (!touchScroll && touchStart.y > 96 && touchStart.y < 646) {
                // Find a link under a tap, with a little room around its words for a finger
                float x = touchStart.x, y = touchStart.y - PAGE_TOP + scroll;
                for (const ManualLayout::Text &text : layout.texts) {
                    if (text.link >= 0 && x >= text.x - 8 && x <= text.x + text.w + 8 && y >= text.y - 6 &&
                            y <= text.y + text.size * 1.25f + 6) {
                        follow = layout.links[text.link];
                        break;
                    }
                }
            }
            touchStarted = false;
        }
        scroll = std::max(0.0f, std::min(maxScroll, scroll));

        endFrame();
        if (back) return;
        if (!follow.empty()) {
            followLink(follow);
            follow.clear();
        }

        // Show the page's links, following the one chosen
        if (links) {
            uint32_t chosen = menu("Links", linkItems, linkIndex, "", "", "Open");
            if (chosen & defaultKeys[INPUT_A])
                followLink(linkTargets[linkIndex]);
        }
    }
}

void ConsoleUI::manualMenu() {
    // List the pages as the wiki's sidebar does, under its section names
    std::vector<MenuItem> items;
    std::vector<std::string> targets;
    for (const std::string &line : split(manualContents, '\n')) {
        size_t tab = line.find('\t');
        if (tab == std::string::npos) continue;
        std::string to = line.substr(0, tab), label = line.substr(tab + 1);
        items.push_back(to.empty() ? MenuItem(label, true) : MenuItem(label));
        targets.push_back(to);
    }

    int index = 0;
    while (true) {
        uint32_t pressed = menu("Manual", items, index, "", "", "Open");
        if (!(pressed & defaultKeys[INPUT_A])) return;
        if (!targets[index].empty()) manualPage(targets[index]);
    }
}
