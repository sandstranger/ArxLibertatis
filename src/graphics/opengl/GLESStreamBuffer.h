/*
 * Copyright 2026 Arx Libertatis Team (see the AUTHORS file)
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

#ifndef ARX_GRAPHICS_OPENGL_GLESSTREAMBUFFER_H
#define ARX_GRAPHICS_OPENGL_GLESSTREAMBUFFER_H

#ifdef ANDROID

#include <cstddef>
#include <vector>

#include "graphics/opengl/OpenGLUtil.h"
#include "platform/Platform.h"

/*!
 * Whether the GPU is done with a frame: one fence a presented frame, for everything that must not touch what a
 * queued draw may still read (the slots of the streams below, a frame read back for a save's picture).
 *
 * A tile GPU renders a frame when it is swapped. Asking about the frame inside its render pass is either a flush
 * (the pass is cut in two: the tiles are stored, then loaded again) or a wait for work nobody submitted. So:
 * - the fence is made right after the swap, where no render pass is open. Under ANGLE it takes the serial of what
 *   the swap submitted, a native driver sends it with the next swap;
 * - the fences are asked once a frame, at the same place, oldest first: glClientWaitSync() without a timeout (it
 *   returns at once) and without GL_SYNC_FLUSH_COMMANDS_BIT (it submits nothing);
 * - nothing waits for the GPU. Who finds its frame not done takes another buffer (GLESStreamBuffer) or asks again
 *   in the next frame (the save's picture).
 */
class GLESFrameFences {

public:

	GLESFrameFences() = default;
	GLESFrameFences(const GLESFrameFences &) = delete;
	GLESFrameFences & operator=(const GLESFrameFences &) = delete;

	//! Right after a swap: \a frames frames are presented (frame numbers below it), the last of them just now
	void presented(u64 frames);

	//! The GPU is done with frame number \a frame, as of the last presented()
	bool done(u64 frame) const { return frame < m_doneBefore; }

	//! Deletes the fences (the context is current)
	void destroy();
	//! The context is gone with its fences
	void forget();

private:

	static const size_t MaxPending = 8;

	struct Pending {
		GLsync fence = nullptr;
		u64 frames = 0; //!< Frames issued before the fence
	};

	Pending m_pending[MaxPending];
	size_t m_count = 0;
	u64 m_fenced = 0;     //!< The frames below this number have a fence behind them
	u64 m_doneBefore = 0; //!< The GPU is done with the frames below this number

};

/*!
 * Data the GPU reads in the frame it is written: vertices and indices of the streamed draws, the light uniform
 * blocks.
 *
 * The buffer has four slots, one per frame: a frame writes into its slot only, and the slot is written again four
 * frames later, if the GPU is done with the frame that wrote it (GLESFrameFences: the swaps since then submitted
 * it). If it is not, the stream moves to a new buffer and the old one lives until the GPU is done with it: no
 * wait, no flush. Nothing is ever orphaned, respecified or written while the GPU may read it.
 *
 * With GL_EXT_buffer_storage (OpenGL ES 3.1+, native drivers and ANGLE) the buffer is mapped once, persistently,
 * for explicit flushes (never coherent): writes go straight into the mapping and flush() makes the bytes written
 * since the last flush visible with glFlushMappedBufferRange() before the draws that read them, only those (a
 * reservation written a little at a time flushes what was written, not the whole of it). Without it the same slots
 * are written through a staging copy, one unsynchronized glMapBufferRange() of the written bytes a flush.
 *
 * A frame that needs more than its slot moves the stream to a new buffer with bigger slots; the old buffer stays
 * alive (queued draws read it) until the GPU is done with the last frame that used it.
 */
class GLESStreamBuffer {

public:

	static const size_t SlotCount = 4;

	//! Where an allocation went: the draws bind buffer at offset
	struct Allocation {
		void * data = nullptr;
		GLuint buffer = GL_NONE;
		size_t offset = 0;
	};

	GLESStreamBuffer() = default;
	GLESStreamBuffer(const GLESStreamBuffer &) = delete;
	GLESStreamBuffer & operator=(const GLESStreamBuffer &) = delete;
	~GLESStreamBuffer();

	/*!
	 * \param name       for the log
	 * \param slotSize   bytes a frame can write before the stream moves to bigger slots
	 * \param alignment  of every allocation (the uniform buffer offset alignment for uniform blocks)
	 * \param persistent GL_EXT_buffer_storage is there (see OpenGLRenderer::initialize())
	 */
	bool create(const char * name, size_t slotSize, size_t alignment, bool persistent);
	//! Deletes the buffers (the context is current)
	void destroy();
	//! The context is gone with its objects: only the names are dropped
	void forget();

	/*!
	 * The frame's slot, last written SlotCount frames ago: a new buffer if the GPU is not done with that frame.
	 * Buffers left behind are deleted once the GPU is done with them. Call it after \a fences were asked
	 * (GLESFrameFences::presented()), before anything is drawn.
	 */
	void beginFrame(u64 frame, const GLESFrameFences & fences);
	//! Makes the frame's last writes visible and notes that its slot was written
	void endFrame();

	/*!
	 * Room for bytes in the frame's slot, at the stream's alignment, or at a multiple of stride when given (vertices:
	 * the offset divided by the vertex size is the first vertex of a draw from the buffer bound at 0, so the vertex
	 * array object's binding does not change between draws). Valid until the end of the frame: the draws reading it
	 * are issued after flush().
	 * \param written the caller fills all of it now; false: a reservation, markWritten() says what was written
	 */
	Allocation allocate(size_t bytes, size_t stride = 0, bool written = true);

	//! Bytes written into an allocation of this frame (it may be in a buffer the stream has left since)
	void markWritten(GLuint buffer, size_t offset, size_t bytes);

	//! Makes what was written since the last flush visible to the commands that follow
	void flush() {
		if(m_dirtyEnd > m_dirtyBegin) {
			flushPending();
		}
	}

	bool persistent() const { return m_persistent; }
	GLuint buffer() const { return m_buffer; }

	//! The binding of GL_COPY_WRITE_BUFFER, which the streams use for their flushes and maps, is unknown again
	static void forgetCopyBinding();

private:

	struct Retired {
		GLuint buffer = GL_NONE;
		u64 lastFrame = 0; //!< The last frame whose draws read it
		bool persistent = false;
		std::vector<char> staging; //!< Without buffer storage: the slot's copy, for writes into its reservations
		size_t stagingStart = 0;   //!< the buffer offset of staging[0]
	};

	bool createBuffer(size_t slotSize);
	//! The buffer is left behind: queued draws of frames up to \a lastFrame read it
	void retire(u64 lastFrame);
	void grow(size_t bytes);
	void renew();
	void flushPending();
	//! Writes into a buffer the stream has left: made visible at once
	void writeRetired(const Retired & retired, size_t offset, size_t bytes);
	static void bindCopy(GLuint buffer);

	const char * m_name = "";
	bool m_persistent = false;
	size_t m_alignment = 4;
	size_t m_slotSize = 0;

	GLuint m_buffer = GL_NONE;
	char * m_mapping = nullptr;          //!< The persistent mapping of the whole buffer
	std::vector<char> m_staging;         //!< Without buffer storage: what the next flush writes
	u64 m_slotFrame[SlotCount] = {};     //!< The frame that wrote the slot last
	bool m_slotWritten[SlotCount] = {};  //!< m_slotFrame is one

	u64 m_frame = 0;                     //!< The frame begun
	size_t m_slot = 0;
	size_t m_head = 0;                   //!< Next free byte (in the buffer) of the frame's slot
	size_t m_dirtyBegin = 0;             //!< Written and not flushed yet: [m_dirtyBegin, m_dirtyEnd) of the buffer
	size_t m_dirtyEnd = 0;
	bool m_used = false;                 //!< The frame wrote into its slot
	size_t m_renewed = 0;                //!< Times a slot was still read by the GPU (for the log)

	std::vector<Retired> m_retired;

};

#endif // ANDROID

#endif // ARX_GRAPHICS_OPENGL_GLESSTREAMBUFFER_H
