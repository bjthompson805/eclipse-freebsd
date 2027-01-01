/*
 This file is part of Darling.

 Copyright (C) 2026 Darling developers

 Darling is free software: you can redistribute it and/or modify
 it under the terms of the GNU General Public License as published by
 the Free Software Foundation, either version 3 of the License, or
 (at your option) any later version.

 Darling is distributed in the hope that it will be useful,
 but WITHOUT ANY WARRANTY; without even the implied warranty of
 MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 GNU General Public License for more details.

 You should have received a copy of the GNU General Public License
 along with Darling.  If not, see <http://www.gnu.org/licenses/>.
 */

// Keeps the general pasteboard in step with the clipboard of the user's Wayland compositor, for the programs without a
// window (pbcopy, pbpaste, osascript). pboard keeps the pasteboards themselves, but launchd starts it outside the
// desktop's session, where it cannot reach the compositor. CoreGraphics starts this program when a tool first uses the
// general pasteboard, and it runs until the compositor goes.

#import <CoreGraphics/CGSSelection.h>

int main(void) {
    return _CGSHostClipboardServe();
}
