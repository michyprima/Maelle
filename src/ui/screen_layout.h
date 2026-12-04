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

#pragma once

class ScreenLayout {
public:
    static int screenPosition;
    static int screenRotation;
    static int rotateDisplays; // Both, TV Only, GamePad Only
    static int rotateCamera; // Off, Crop, Black Bars
    static int screenArrangement;
    static int screenSizing; // Even, Enlarge Top, Enlarge Bottom, Lean Top, Lean Bottom
    static int screenGap;
    static int aspectRatio;
    static int integerScale;
    static int gbaCrop;

    // Set by frontends while a second display is available; arrangements 4 and 5 then give it the bottom screen, like
    // single screen arrangement, and are horizontal and vertical otherwise
    static bool splitDisplays;
    // Whether screen sizing makes the bottom screen the larger one, or the one shown on the TV with a single screen
    static bool bottomFavoured() { return screenSizing == 2 || screenSizing == 4; }

    static int arrangement() {
        if (screenArrangement < 4) return screenArrangement;
        return splitDisplays ? 3 : (screenArrangement == 4) ? 2 : 1;
    }

    int winWidth = 0, winHeight = 0;
    int minWidth = 0, minHeight = 0;
    int topX = 0, botX = 0;
    int topY = 0, botY = 0;
    int topWidth = 0, botWidth = 0;
    int topHeight = 0, botHeight = 0;

    // Set by frontends while a screen frame is drawn on this display, so its hinge and camera show; stacked screens are
    // kept apart, and a single screen off the display's bottom edge, or its top edge when it's the bottom screen, by at
    // least the hinge at its thinnest and the borders around the screens
    bool frameHinge = false;
    bool singleIsBottom = false;

    // Set by frontends for the GamePad's layout, so rotating only the TV or only the GamePad leaves the other upright;
    // update sets the rotation this display's screens are drawn with
    bool gamepad = false;
    int rotation = 0;

    static void addSettings();
    int hingeReserve(bool single = false);
    int hingeRoom(bool single = false);
    int hingeKeep(int extra);
    void update(int winWidth, int winHeight, bool gbaMode, bool splitScreens = false);

    int getTouchX(int x, int y);
    int getTouchY(int x, int y);
};
