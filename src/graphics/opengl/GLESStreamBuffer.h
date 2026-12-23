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
 * Data the GPU reads in the frame it is written: vertices and indices of the streamed draws, the light uniform
 * blocks.
 *
 * The buffer has four slots, one per frame: a frame writes into its slot only, its end puts a fence behind the
 * slot, and the slot is written again four frames later after that fence (a wait without the flush bit: the swaps
 * since then submitted it). Nothing is ever orphaned, respecified or written while the GPU may read it.
 *
 * With GL_EXT_buffer_storage (OpenGL ES 3.1+, native drivers and ANGLE) the buffer is mapped once, persistently,
 * for explicit flushes (never coherent): writes go straight into the mapping and flush() makes the bytes written
 * since the last flush visible with glFlushMappedBufferRange() before the draws that read them, only those (a
 * reservation written a little at a time flushes what was written, not the whole of it). Without it the same slots
 * are written through a staging copy, one unsynchronized glMapBufferRange() of the written bytes a flush.
 *
 * A frame that needs more than its slot moves the stream to a new buffer with bigger slots; the old buffer stays
 * alive (queued draws read it) until a fence after its last use passed.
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

	//! The frame's slot: written again once its fence from SlotCount frames ago passed
	void beginFrame(u64 frame);
	//! A fence behind the frame's writes; buffers left behind are deleted once their fences passed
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
		GLsync fence = nullptr; //!< null: fenced by the next endFrame()
		GLsync slotFences[SlotCount] = {};
		bool persistent = false;
		std::vector<char> staging; //!< Without buffer storage: the slot's copy, for writes into its reservations
		size_t stagingStart = 0;   //!< the buffer offset of staging[0]
	};

	bool createBuffer(size_t slotSize);
	void grow(size_t bytes);
	void flushPending();
	//! Writes into a buffer the stream has left: made visible at once
	void writeRetired(const Retired & retired, size_t offset, size_t bytes);
	static void bindCopy(GLuint buffer);
	static void deleteFence(GLsync & fence);

	const char * m_name = "";
	bool m_persistent = false;
	size_t m_alignment = 4;
	size_t m_slotSize = 0;

	GLuint m_buffer = GL_NONE;
	char * m_mapping = nullptr;          //!< The persistent mapping of the whole buffer
	std::vector<char> m_staging;         //!< Without buffer storage: what the next flush writes
	GLsync m_fences[SlotCount] = {};

	size_t m_slot = 0;
	size_t m_head = 0;                   //!< Next free byte (in the buffer) of the frame's slot
	size_t m_dirtyBegin = 0;             //!< Written and not flushed yet: [m_dirtyBegin, m_dirtyEnd) of the buffer
	size_t m_dirtyEnd = 0;
	bool m_used = false;                 //!< The frame wrote into its slot

	std::vector<Retired> m_retired;

};

#endif // ANDROID

#endif // ARX_GRAPHICS_OPENGL_GLESSTREAMBUFFER_H
