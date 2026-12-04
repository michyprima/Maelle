/*
    Copyright 2019-2026 Hydr8gon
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

#include <algorithm>

#include "screen_layout.h"
#include "../core/defines.h"
#include "../core/settings.h"

int ScreenLayout::screenPosition = 0;
int ScreenLayout::screenRotation = 0;
int ScreenLayout::rotateDisplays = 0;
int ScreenLayout::rotateCamera = 0;
int ScreenLayout::screenArrangement = 0;
int ScreenLayout::screenSizing = 0;
int ScreenLayout::screenGap = 0;
int ScreenLayout::aspectRatio = 0;
int ScreenLayout::integerScale = 0;
int ScreenLayout::gbaCrop = 1;
bool ScreenLayout::splitDisplays = false;

void ScreenLayout::addSettings() {
    // Define the layout settings
    std::vector<Setting> layoutSettings = {
        Setting("screenPosition", &screenPosition, false, true),
        Setting("screenRotation", &screenRotation, false, true),
        Setting("rotateDisplays", &rotateDisplays, false, true),
        Setting("rotateCamera", &rotateCamera, false, true),
        Setting("screenArrangement", &screenArrangement, false, true),
        Setting("screenSizing", &screenSizing, false, true),
        Setting("screenGap", &screenGap, false, true),
        Setting("aspectRatio", &aspectRatio, false, true),
        Setting("integerScale", &integerScale, false, true),
        Setting("gbaCrop", &gbaCrop, false, true)
    };

    // Add the layout settings
    Settings::add(layoutSettings);
}

static void leanScales(float across, float along, float winAcross, float winAlong, bool integer, float &large, float &small) {
    // Scale two screens placed next to each other along one direction so the small one is 3/4 the size of the large
    // one, like 4x and 3x side by side at 1080p, or with integer scaling, the nearest whole scale to that below the
    // large one's
    if (!integer) {
        large = std::min(winAcross / across, winAlong / (along * 1.75f));
        small = large * 0.75f;
        return;
    }
    auto smallOf = [](int l) { return (l > 1) ? std::min(l - 1, (l * 3 + 2) / 4) : 1; };
    int l = std::max(1, (int)std::min(winAcross / across, winAlong / along));
    while (l > 1 && (l + smallOf(l)) * along > winAlong) l--;
    large = l;
    small = smallOf(l);
}

int ScreenLayout::hingeReserve(bool single) {
    // Give the space the screens always leave for a frame's hinge, even if it makes them smaller, which is the hinge at
    // its thinnest and the borders the frame draws around the screens beside it
    // A single screen without integer scaling, or even screens without a gap or integer scaling, fill the window as
    // without a frame, with the hinge behind them
    if (!frameHinge || (!integerScale && (single || (!screenSizing && !screenGap)))) return 0;
    return int((single ? 32 + 10 : 32 + 20) * winHeight / 720.0f + 0.5f);
}

int ScreenLayout::hingeRoom(bool single) {
    // Give the space to keep for a frame's hinge, as the gap between stacked screens, or the part of the window a
    // single screen is centered outside of
    // Screens are centered in their spaces beside the hinge if the window has room left over for the whole hinge and
    // the borders the frame draws around them, and otherwise keep what's always left for it, where it's drawn thinner
    if (!frameHinge || !hingeReserve(single)) return 0;
    float s = winHeight / 720.0f;
    int extra = winHeight - topHeight - (single ? 0 : botHeight), least = hingeReserve(single);
    if (extra < least) return std::max(0, extra);
    if (single) return (extra >= (52 + 20) * s) ? int(52 * s + 0.5f) : least;
    if (extra < (52 + 40) * s) return least;
    return int((52 * s + extra) / 2 + 0.5f);
}

int ScreenLayout::hingeKeep(int extra) {
    // Give the distance to keep a screen pushed toward a frame's hinge from the window's edge, which is the hinge and
    // the border the frame draws around the screen, or less with the border over the hinge's edge if there isn't room
    if (!frameHinge || !hingeReserve(true)) return 0;
    return std::max(0, std::min(extra, int(62 * winHeight / 720.0f + 0.5f)));
}

void ScreenLayout::update(int winWidth, int winHeight, bool gbaMode, bool splitScreens) {
    // Update the window dimensions
    this->winWidth = winWidth;
    this->winHeight = winHeight;

    // Set the screen dimensions based on mode and aspect ratio
    bool gba = (gbaMode && gbaCrop);
    int width, height = (gba ? 160 : 192);
    switch (aspectRatio) {
        default: width = (gba ? 240 : 256); break; // Default
        case 1: width = (gba ? 256 : 308); break; // 16:10
        case 2: width = (gba ? 284 : 342); break; // 16:9
        case 3: width = (gba ? 320 : 384); break; // 18:9
    }

    // Rotate this display's screens unless only the other display is rotated, and swap their dimensions if they are
    rotation = (rotateDisplays == (gamepad ? 1 : 2)) ? 0 : screenRotation;
    if (rotation)
        SWAP(width, height);

    if (arrangement() == 3 || gba || splitScreens) { // Single screen
        // Set the minimum dimensions for the layout
        minWidth = width;
        minHeight = height;
        if (winWidth < minWidth) winWidth = minWidth;
        if (winHeight < minHeight) winHeight = minHeight;

        // Scale the screen to the size of the window, less what's always left for a frame's hinge
        int fitHeight = winHeight - hingeReserve(true);
        float baseRatio = (float)width / height;
        float screenRatio = (float)winWidth / fitHeight;
        float scale = ((baseRatio > screenRatio) ? ((float)winWidth / width) : ((float)fitHeight / height));
        if (integerScale) scale = (int)scale;

        // Calculate the dimensions of the screen
        topWidth = botWidth = scale * width;
        topHeight = botHeight = scale * height;

        // Position the screen horizontally
        if (screenPosition == 3) // Left
            topX = botX = 0;
        else if (screenPosition == 4) // Right
            topX = botX = winWidth - topWidth;
        else // Center, Top, Bottom
            topX = botX = (winWidth - topWidth) / 2;

        // Position the screen vertically, off a frame's hinge if it fits beside it
        // At the top or bottom, it's against the window's edge or kept its border away from the hinge
        int hinge = hingeRoom(true), start = singleIsBottom ? hinge : 0, keep = hingeKeep(winHeight - topHeight);
        if (screenPosition == 1) // Top
            topY = botY = singleIsBottom ? keep : 0;
        else if (screenPosition == 2) // Bottom
            topY = botY = winHeight - topHeight - (singleIsBottom ? 0 : keep);
        else // Center, Left, Right
            topY = botY = start + (winHeight - hinge - topHeight) / 2;
    }
    else { // Dual screens
        // Determine the screen arrangement based on the current settings
        // In automatic mode, the arrangement is horizontal if rotated and vertical otherwise
        bool vertical = (arrangement() == 1 || (arrangement() == 0 && rotation == 0));

        // Determine the screen gap based on the current setting
        int gap = (screenGap ? (12 * (1 << screenGap)) : 0);
        if (gap > 96) gap = 96;

        float largeScale, smallScale;

        // Calculate the scale of each screen
        // When calculating scale, if the window is wider than the screen, the screen is scaled to the height of the window
        // If the window is taller than the screen, the screen is scaled to the width of the window
        // If gap is enabled, each screen is given half of the gap as extra weight for scaling
        // This results in a gap that is scaled with the screens, and averages if the screens are different scales
        if (vertical) {
            // With a frame's hinge between the screens, a screen gap narrower than it is left out, so the hinge sets
            // the gap instead
            bool withGap = screenGap;
            while (true) {
                // Add the extra gap weight if enabled
                if (withGap) height += gap / 2;

                // Set the minimum dimensions for the layout
                minWidth = width;
                minHeight = height * 2;
                if (winWidth < minWidth) winWidth = minWidth;
                if (winHeight < minHeight) winHeight = minHeight;

                // Leave out what's always left for a frame's hinge when there's no screen gap
                int fitHeight = winHeight - (withGap ? 0 : hingeReserve());

                if (screenSizing == 0) { // Even
                    // Scale both screens to the size of the window
                    float baseRatio = (float)width / (height * 2);
                    float screenRatio = (float)winWidth / fitHeight;
                    largeScale = ((baseRatio > screenRatio) ? ((float)winWidth / width) : ((float)fitHeight / (height * 2)));
                    if (integerScale) largeScale = (int)largeScale;
                    smallScale = largeScale;
                }
                else if (screenSizing >= 3) { // Lean Top/Bottom
                    leanScales(width, height, winWidth, fitHeight, integerScale, largeScale, smallScale);
                }
                else { // Enlarge Top/Bottom
                    float baseRatio = (float)width / height;

                    // Scale the large screen to the size of the window minus room for the smaller screen
                    float largeRatio = (float)winWidth / (fitHeight - height);
                    largeScale = ((baseRatio > largeRatio) ? ((float)winWidth / width) : ((float)(fitHeight - height) / height));
                    if (integerScale) largeScale = (int)largeScale;

                    // Scale the small screen to the remaining window space
                    float smallRatio = (float)winWidth / (fitHeight - largeScale * height);
                    smallScale = ((baseRatio > smallRatio) ? ((float)winWidth / width) : ((float)(fitHeight - largeScale * height) / height));
                    if (integerScale) smallScale = (int)smallScale;
                }

                // Remove the extra gap weight for the next calculations
                if (withGap) height -= gap / 2;

                if (!withGap || !hingeReserve() || (largeScale + smallScale) * gap / 2 >= hingeReserve()) break;
                withGap = false;
            }
        }
        else { // Horizontal
            // Add the extra gap weight if enabled
            if (screenGap) width += gap / 2;

            // Set the minimum dimensions for the layout
            minWidth = width * 2;
            minHeight = height;
            if (winWidth < minWidth) winWidth = minWidth;
            if (winHeight < minHeight) winHeight = minHeight;

            if (screenSizing == 0) { // Even
                // Scale both screens to the size of the window
                float baseRatio = (float)(width * 2) / height;
                float screenRatio = (float)winWidth / winHeight;
                largeScale = ((baseRatio > screenRatio) ? ((float)winWidth / (width * 2)) : ((float)winHeight / height));
                if (integerScale) largeScale = (int)largeScale;
                smallScale = largeScale;
            }
            else if (screenSizing >= 3) { // Lean Top/Bottom
                leanScales(height, width, winHeight, winWidth, integerScale, largeScale, smallScale);
            }
            else { // Enlarge Top/Enlarge Bottom
                float baseRatio = (float)width / height;

                // Scale the large screen to the size of the window minus room for the smaller screen
                float largeRatio = (float)(winWidth - width) / winHeight;
                largeScale = ((baseRatio > largeRatio) ? ((float)(winWidth - width) / width) : ((float)winHeight / height));
                if (integerScale) largeScale = (int)largeScale;

                // Scale the small screen to the remaining window space
                float smallRatio = (float)(winWidth - largeScale * width) / winHeight;
                smallScale = ((baseRatio > smallRatio) ? ((float)(winWidth - largeScale * width) / width) : ((float)winHeight / height));
                if (integerScale) smallScale = (int)smallScale;
            }

            // Remove the extra gap weight for the next calculations
            if (screenGap) width -= gap / 2;
        }

        // Calculate the dimensions of each screen
        if (screenSizing == 1 || screenSizing == 3) { // Enlarge/Lean Top
            topWidth = largeScale * width;
            botWidth = smallScale * width;
            topHeight = largeScale * height;
            botHeight = smallScale * height;
        }
        else { // Even/Enlarge/Lean Bottom
            topWidth = smallScale * width;
            botWidth = largeScale * width;
            topHeight = smallScale * height;
            botHeight = largeScale * height;
        }

        // Calculate the positions of each screen, placed next to each other vertically or horizontally
        if (vertical) {
            // Position the screens horizontally
            if (screenPosition == 3) { // Left
                topX = 0;
                botX = 0;
            }
            else if (screenPosition == 4) { // Right
                topX = winWidth - topWidth;
                botX = winWidth - botWidth;
            }
            else { // Center, Top, Bottom
                topX = (winWidth - topWidth) / 2;
                botX = (winWidth - botWidth) / 2;
            }

            // Swap the screens if rotated clockwise to keep the top above the bottom
            if (rotation == 1) { // Clockwise
                botY = (winHeight - botHeight - topHeight) / 2;
                topY = botY + botHeight;

                // Add the gap between the screens if enabled, or the room for a frame's hinge if that's more
                int room = hingeRoom();
                if (screenGap && room <= (largeScale * gap + smallScale * gap) / 2) {
                    botY -= (largeScale * gap + smallScale * gap) / 4;
                    topY += (largeScale * gap + smallScale * gap) / 4;
                }
                else {
                    botY -= room / 2;
                    topY += room - room / 2;
                }

                // Position the screen vertically
                if (screenPosition == 1) { // Top
                    topY -= botY;
                    botY -= botY;
                }
                else if (screenPosition == 2) { // Bottom
                    topY += botY;
                    botY += botY;
                }
            }
            else { // None/Counter-Clockwise
                topY = (winHeight - topHeight - botHeight) / 2;
                botY = topY + topHeight;

                // Add the gap between the screens if enabled, or the room for a frame's hinge if that's more
                int room = hingeRoom();
                if (screenGap && room <= (largeScale * gap + smallScale * gap) / 2) {
                    topY -= (largeScale * gap + smallScale * gap) / 4;
                    botY += (largeScale * gap + smallScale * gap) / 4;
                }
                else {
                    topY -= room / 2;
                    botY += room - room / 2;
                }

                // Position the screen vertically
                if (screenPosition == 1) { // Top
                    botY -= topY;
                    topY -= topY;
                }
                else if (screenPosition == 2) { // Bottom
                    botY += topY;
                    topY += topY;
                }
            }
        }
        else { // Horizontal
            // Position the screen vertically
            if (screenPosition == 1) { // Top
                topY = 0;
                botY = 0;
            }
            else if (screenPosition == 2) { // Bottom
                topY = winHeight - topHeight;
                botY = winHeight - botHeight;
            }
            else { // Center, Left, Right
                topY = (winHeight - topHeight) / 2;
                botY = (winHeight - botHeight) / 2;
            }

            // Swap the screens if rotated clockwise to keep the top above the bottom
            if (rotation == 1) { // Clockwise
                botX = (winWidth - botWidth - topWidth) / 2;
                topX = botX + botWidth;

                // Add the gap between the screens if enabled
                if (screenGap) {
                    botX -= (largeScale * gap + smallScale * gap) / 4;
                    topX += (largeScale * gap + smallScale * gap) / 4;
                }

                // Position the screen horizontally
                if (screenPosition == 3) { // Left
                    topX -= botX;
                    botX -= botX;
                }
                else if (screenPosition == 4) { // Right
                    topX += botX;
                    botX += botX;
                }
            }
            else { // None/Counter-Clockwise
                topX = (winWidth - topWidth - botWidth) / 2;
                botX = topX + topWidth;

                // Add the gap between the screens if enabled
                if (screenGap) {
                    topX -= (largeScale * gap + smallScale * gap) / 4;
                    botX += (largeScale * gap + smallScale * gap) / 4;
                }

                // Position the screen horizontally
                if (screenPosition == 3) { // Left
                    botX -= topX;
                    topX -= topX;
                }
                else if (screenPosition == 4) { // Right
                    botX += topX;
                    topX += topX;
                }
            }
        }
    }
}

int ScreenLayout::getTouchX(int x, int y) {
    // Map window coordinates to an X-coordinate on the touch screen
    switch (rotation) {
        case 0: return (x - botX) * 256 / botWidth; // None
        case 1: return (y - botY) * 256 / botHeight; // Clockwise
        default: return 255 - (y - botY) * 256 / botHeight; // Counter-clockwise
    }
}

int ScreenLayout::getTouchY(int x, int y) {
    // Map window coordinates to a Y-coordinate on the touch screen
    switch (rotation) {
        case 0: return (y - botY) * 192 / botHeight; // None
        case 1: return 191 - (x - botX) * 192 / botWidth; // Clockwise
        default: return (x - botX) * 192 / botWidth; // Counter-clockwise
    }
}
