/*
 * Copyright 2011-2022 Arx Libertatis Team (see the AUTHORS file)
 *
 * This file is part of Arx Libertatis.
 *
 * Arx Libertatis is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * Arx Libertatis is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with Arx Libertatis.  If not, see <http://www.gnu.org/licenses/>.
 */
/* Based on:
===========================================================================
ARX FATALIS GPL Source Code
Copyright (C) 1999-2010 Arkane Studios SA, a ZeniMax Media company.

This file is part of the Arx Fatalis GPL Source Code ('Arx Fatalis Source Code'). 

Arx Fatalis Source Code is free software: you can redistribute it and/or modify it under the terms of the GNU General Public 
License as published by the Free Software Foundation, either version 3 of the License, or (at your option) any later version.

Arx Fatalis Source Code is distributed in the hope that it will be useful, but WITHOUT ANY WARRANTY; without even the implied 
warranty of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

You should have received a copy of the GNU General Public License along with Arx Fatalis Source Code.  If not, see 
<http://www.gnu.org/licenses/>.

In addition, the Arx Fatalis Source Code is also subject to certain additional terms. You should have received a copy of these 
additional terms immediately following the terms and conditions of the GNU General Public License which accompanied the Arx 
Fatalis Source Code. If not, please request a copy in writing from Arkane Studios at the address below.

If you have questions concerning this license or the applicable additional terms, you may contact in writing Arkane Studios, c/o 
ZeniMax Media Inc., Suite 120, Rockville, Maryland 20850 USA.
===========================================================================
*/
// Code: Cyril Meynier
//
// Copyright (c) 1999-2001 ARKANE Studios SA. All rights reserved

#ifndef ARX_AI_ANCHORS_H
#define ARX_AI_ANCHORS_H

#include <atomic>
#include <vector>

#include "math/Vector.h"
#include "util/Flags.h"

class Entity;

/*!
 * A flag that scripts set while the pathfinder's thread reads it: a search sees either value
 */
class AnchorFlag {
	
	std::atomic<bool> m_value;
	
public:
	
	/* implicit */ AnchorFlag(bool value) : m_value(value) { }
	AnchorFlag(const AnchorFlag & other) : m_value(bool(other)) { }
	
	AnchorFlag & operator=(const AnchorFlag & other) { return *this = bool(other); }
	AnchorFlag & operator=(bool value) {
		m_value.store(value, std::memory_order_relaxed);
		return *this;
	}
	
	/* implicit */ operator bool() const { return m_value.load(std::memory_order_relaxed); }
	
};

struct ANCHOR_DATA {
	
	std::vector<long> linked;
	Vec3f pos;
	float radius;
	float height;
	AnchorFlag blocked;
	
	ANCHOR_DATA()
		: pos(0.f)
		, radius(0)
		, height(0)
		, blocked(false)
	{ }
	
};

extern std::vector<ANCHOR_DATA> g_anchors;

/*!
 * Clears all Anchor data from a Background
 */
void AnchorData_ClearAll();

void ANCHOR_BLOCK_By_IO(Entity * io, bool blocked);
void ANCHOR_BLOCK_Clear();

#endif // ARX_AI_ANCHORS_H
