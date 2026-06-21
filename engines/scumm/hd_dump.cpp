/* ScummVM - Graphic Adventure Engine
 *
 * ScummVM is the legal property of its developers, whose names
 * are too numerous to list here. Please refer to the COPYRIGHT
 * file distributed with this source distribution.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 *
 */

// Stage 1 of the MI1/MI2 HD porting effort: a read-only, off-by-default side-channel that
// extracts the pure room background of the HD target (MI1/MI2 VGA DOS) as an INDEXED PNG
// (dump/room_<id>.png) and the active palette-cycling ranges (cycles.json). The output is
// consumed by tools/mi_hd_upscale.py. This never alters composition, rendering, input or
// the screen output: it only reads engine state and writes files when explicitly enabled.

#include "common/file.h"
#include "common/fs.h"

#include "graphics/surface.h"
#include "image/png.h"

#include "scumm/scumm.h"
#include "scumm/gfx.h"
#include "scumm/resource.h"

namespace Scumm {

bool ScummEngine::ensureDumpDir() {
	Common::FSNode dir("dump");
	if (dir.exists())
		return true;
	if (!dir.createDirectory()) {
		warning("HD dump: could not create the 'dump' directory");
		return false;
	}
	return true;
}

bool ScummEngine::writeIndexedPng(const Common::String &path, const byte *idx, int w, int h, int pitch, const byte *palette) {
#ifdef USE_PNG
	// Wrap the raw indices in a CLUT8 surface so Image::writePNG emits an indexed PNG
	// (color type 3) with the palette embedded and the indices preserved verbatim.
	Graphics::Surface surf;
	surf.init(w, h, pitch, const_cast<byte *>(idx), Graphics::PixelFormat::createFormatCLUT8());

	Common::DumpFile f;
	if (!f.open(Common::Path(path)))
		return false;

	bool ok = Image::writePNG(f, surf, palette, 256);
	f.close();
	return ok;
#else
	warning("HD dump: PNG support (USE_PNG) not compiled in; cannot write %s", path.c_str());
	return false;
#endif
}

void ScummEngine::writeCyclesJson() {
	Common::String json = "{\n";
	for (uint k = 0; k < _hdDumpCycles.size(); ++k) {
		const HdCycleDump &e = _hdDumpCycles[k];
		json += Common::String::format("  \"%02d\": [", e.roomId);
		for (uint i = 0; i < e.ranges.size(); ++i)
			json += Common::String::format("%s[%d, %d]", i ? ", " : "", e.ranges[i].x, e.ranges[i].y);
		json += (k + 1 < _hdDumpCycles.size()) ? "],\n" : "]\n";
	}
	json += "}\n";

	Common::DumpFile f;
	if (f.open(Common::Path("cycles.json"))) {
		f.write(json.c_str(), json.size());
		f.close();
	} else {
		warning("HD dump: could not write cycles.json");
	}
}

void ScummEngine::dumpRoomBackgroundHD() {
	// Only for the HD target (MI1/MI2 VGA DOS, where _hdScale > 1) and once the room is loaded.
	if (_hdScale <= 1 || _roomWidth <= 0 || _roomHeight <= 0)
		return;

	byte *room = getResourceAddress(rtRoom, _roomResource);
	if (!room)
		return;

	// Decode the FULL room background (scroll width included), pure (no actors/objects).
	const int w = _roomWidth;
	const int h = _roomHeight;
	Common::Array<byte> buf;
	buf.resize((uint)w * h);
	_gdi->drawBitmapToBuffer(room + _IM00_offs, buf.begin(), w, w, h);

	if (!ensureDumpDir())
		return;

	Common::String name = Common::String::format("dump/room_%02d.png", _currentRoom);
	if (writeIndexedPng(name, buf.begin(), w, h, w, _currentPalette))
		debug(1, "HD dump: wrote %s (%dx%d)", name.c_str(), w, h);
	else
		warning("HD dump: failed to write %s", name.c_str());

	// Collect this room's palette-cycling ranges and (re)write cycles.json.
	// Read them straight from the room's CYCL block instead of the runtime _colorCycle:
	// scripts toggle the cycle speed (_colorCycle[i].delay) during gameplay, so by the time
	// startScene() returns the runtime delay can be 0 even though the range cycles in-game.
	HdCycleDump entry;
	entry.roomId = _currentRoom;
	const byte *cyc0 = findResourceData(MKTAG('C', 'Y', 'C', 'L'), room);
	const byte *cyc = cyc0;
	if (cyc) {
		if (_game.features & GF_SMALL_HEADER) {
			// 16 fixed slots: { delay(BE16), start, end }.
			for (int j = 0; j < 16; ++j) {
				cyc += 2; // delay
				byte start = *cyc++;
				byte end = *cyc++;
				if (end > start)
					entry.ranges.push_back(Common::Point(start, end));
			}
		} else {
			// Variable records terminated by a 0 index: { idx, 2 unused, speed(BE16), flags(BE16), start, end }.
			int j;
			while ((j = *cyc++) != 0) {
				if (j < 1 || j > 16)
					break;
				cyc += 6; // 2 unused + speed(2) + flags(2)
				byte start = *cyc++;
				byte end = *cyc++;
				if (end > start)
					entry.ranges.push_back(Common::Point(start, end));
			}
		}
	}
	// Fallback: no CYCL block -> capture whatever is active at runtime.
	if (entry.ranges.empty()) {
		for (int i = 0; i < 16; ++i) {
			if (_colorCycle[i].delay != 0 && _colorCycle[i].end > _colorCycle[i].start)
				entry.ranges.push_back(Common::Point(_colorCycle[i].start, _colorCycle[i].end));
		}
	}
	debug(1, "HD dump: room %d CYCL=%s, %u cycle range(s)", _currentRoom, cyc0 ? "yes" : "no", entry.ranges.size());

	bool updated = false;
	for (uint k = 0; k < _hdDumpCycles.size(); ++k) {
		if (_hdDumpCycles[k].roomId == entry.roomId) {
			_hdDumpCycles[k] = entry;
			updated = true;
			break;
		}
	}
	if (!updated)
		_hdDumpCycles.push_back(entry);

	writeCyclesJson();
}

} // End of namespace Scumm
