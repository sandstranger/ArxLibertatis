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

#include "graphics/opengl/GLESStreamBuffer.h"

#ifdef ANDROID

#include <algorithm>
#include <cstring>

#include "graphics/opengl/GLVertexBuffer.h"
#include "io/log/Logger.h"

namespace {

//! The buffer bound to GL_COPY_WRITE_BUFFER: the streams' own target, nothing else in the renderer binds it
GLuint s_copyBound = GL_NONE;

//! A stream buffer is deleted: the renderer's binding caches (and vertex array objects' ones) must not keep its name
void deleteStreamBuffer(GLuint & buffer) {
	if(buffer == GL_NONE) {
		return;
	}
	if(s_copyBound == buffer) {
		s_copyBound = GL_NONE;
	}
	unbindBuffer(buffer);
	unbindIndexBuffer(buffer);
	// (deleting a mapped buffer unmaps it)
	glDeleteBuffers(1, &buffer);
	buffer = GL_NONE;
}

size_t alignUp(size_t value, size_t alignment) {
	return (value + alignment - 1) / alignment * alignment;
}

} // anonymous namespace

void GLESFrameFences::presented(u64 frames) {

	// The one question a frame, oldest first (a fence passes after the ones before it): no timeout, no flush bit.
	// Anything but "not yet" ends the fence: an error must not leave the streams without slots forever.
	size_t done = 0;
	while(done < m_count && glClientWaitSync(m_pending[done].fence, 0, 0) != GL_TIMEOUT_EXPIRED) {
		m_doneBefore = m_pending[done].frames;
		glDeleteSync(m_pending[done].fence);
		done++;
	}
	if(done) {
		for(size_t i = done; i < m_count; i++) {
			m_pending[i - done] = m_pending[i];
		}
		m_count -= done;
	}

	if(frames == m_fenced) {
		return; // no frame since the last fence (the first frame of a context)
	}

	if(m_count == MaxPending) {
		// More frames behind than the swaps let through: the newest fence stands for the frames since it, too
		glDeleteSync(m_pending[--m_count].fence);
	}
	if(GLsync fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0)) {
		m_pending[m_count].fence = fence;
		m_pending[m_count].frames = frames;
		m_count++;
		m_fenced = frames;
	}
}

void GLESFrameFences::destroy() {
	for(size_t i = 0; i < m_count; i++) {
		glDeleteSync(m_pending[i].fence);
	}
	forget();
}

void GLESFrameFences::forget() {
	// Nothing of a new context is read by the frames of the old one
	m_count = 0;
	m_doneBefore = m_fenced;
}

GLESStreamBuffer::~GLESStreamBuffer() {
	arx_assert(m_buffer == GL_NONE);
}

void GLESStreamBuffer::forgetCopyBinding() {
	s_copyBound = GL_NONE;
}

void GLESStreamBuffer::bindCopy(GLuint buffer) {
	if(s_copyBound != buffer) {
		glBindBuffer(GL_COPY_WRITE_BUFFER, buffer);
		s_copyBound = buffer;
	}
}

bool GLESStreamBuffer::create(const char * name, size_t slotSize, size_t alignment, bool persistent) {

	destroy();

	m_name = name;
	m_alignment = std::max(alignment, size_t(4));
	m_persistent = persistent;

	if(!createBuffer(alignUp(slotSize, m_alignment))) {
		return false;
	}

	LogInfo << "GLES " << m_name << " stream: " << SlotCount << " slots of " << (m_slotSize / 1024) << " KiB, "
	        << (m_persistent ? "persistent mapping (GL_EXT_buffer_storage), explicit flushes"
	                         : "unsynchronized glMapBufferRange of each flush")
	        << ", written again when the frame fences say the GPU is done with a slot";

	return true;
}

bool GLESStreamBuffer::createBuffer(size_t slotSize) {

	m_slotSize = slotSize;
	const size_t size = m_slotSize * SlotCount;

	glGenBuffers(1, &m_buffer);
	if(m_buffer == GL_NONE) {
		return false;
	}
	bindCopy(m_buffer);

	m_mapping = nullptr;
	if(m_persistent) {
		glBufferStorageEXT(GL_COPY_WRITE_BUFFER, GLsizeiptr(size), nullptr, GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT_EXT);
		m_mapping = static_cast<char *>(glMapBufferRange(GL_COPY_WRITE_BUFFER, 0, GLsizeiptr(size),
		                                                 GL_MAP_WRITE_BIT | GL_MAP_PERSISTENT_BIT_EXT
		                                                 | GL_MAP_FLUSH_EXPLICIT_BIT));
		if(!m_mapping) {
			// Storage of a buffer is immutable: a new buffer for the mapped writes
			LogWarning << "GLES " << m_name << " stream: no persistent mapping, unsynchronized maps instead";
			deleteStreamBuffer(m_buffer);
			m_persistent = false;
			glGenBuffers(1, &m_buffer);
			if(m_buffer == GL_NONE) {
				return false;
			}
			bindCopy(m_buffer);
		}
	}
	if(!m_persistent) {
		glBufferData(GL_COPY_WRITE_BUFFER, GLsizeiptr(size), nullptr, GL_STREAM_DRAW);
		m_staging.resize(m_slotSize);
	} else {
		m_staging.clear();
		m_staging.shrink_to_fit();
	}

	for(bool & written : m_slotWritten) {
		written = false;
	}
	m_head = m_slot * m_slotSize;
	m_dirtyBegin = m_dirtyEnd = 0;

	return true;
}

void GLESStreamBuffer::destroy() {

	if(m_buffer != GL_NONE) {
		deleteStreamBuffer(m_buffer);
	}
	for(Retired & retired : m_retired) {
		deleteStreamBuffer(retired.buffer);
	}
	m_retired.clear();

	m_mapping = nullptr;
	m_staging.clear();
	m_slotSize = 0;
	m_head = 0;
	m_dirtyBegin = m_dirtyEnd = 0;
	m_used = false;
}

void GLESStreamBuffer::forget() {
	m_buffer = GL_NONE;
	m_mapping = nullptr;
	for(bool & written : m_slotWritten) {
		written = false;
	}
	m_retired.clear();
	m_staging.clear();
	m_slotSize = 0;
	m_head = 0;
	m_dirtyBegin = m_dirtyEnd = 0;
	m_used = false;
	s_copyBound = GL_NONE;
}

void GLESStreamBuffer::beginFrame(u64 frame, const GLESFrameFences & fences) {

	// Buffers left behind go once the GPU is done with the last frame that read them
	for(size_t i = 0; i < m_retired.size();) {
		if(!fences.done(m_retired[i].lastFrame)) {
			i++;
			continue;
		}
		deleteStreamBuffer(m_retired[i].buffer);
		m_retired.erase(m_retired.begin() + std::ptrdiff_t(i));
	}

	m_frame = frame;

	if(m_buffer == GL_NONE) {
		return;
	}

	m_slot = size_t(frame % SlotCount);

	// Written SlotCount frames ago. A GPU that far behind may still read it for the draws of that frame: the slot
	// is not written and nothing waits for the GPU, the stream moves to a new buffer.
	if(m_slotWritten[m_slot] && !fences.done(m_slotFrame[m_slot])) {
		renew();
		if(m_buffer == GL_NONE) {
			return;
		}
	}
	m_slotWritten[m_slot] = false;

	m_head = m_slot * m_slotSize;
	m_dirtyBegin = m_dirtyEnd = 0;
	m_used = false;
}

void GLESStreamBuffer::endFrame() {

	if(m_buffer == GL_NONE) {
		return;
	}

	flush();

	if(m_used) {
		m_slotFrame[m_slot] = m_frame;
		m_slotWritten[m_slot] = true;
		m_used = false;
	}
}

GLESStreamBuffer::Allocation GLESStreamBuffer::allocate(size_t bytes, size_t stride, bool written) {

	Allocation allocation;
	if(m_buffer == GL_NONE || bytes == 0) {
		return allocation;
	}

	const size_t granularity = stride ? stride : m_alignment;
	size_t position = alignUp(m_head, granularity);
	if(position + bytes > (m_slot + 1) * m_slotSize) {
		grow(bytes + granularity);
		position = alignUp(m_head, granularity);
	}

	m_head = position + bytes;
	m_used = true;
	if(written) {
		markWritten(m_buffer, position, bytes);
	}

	allocation.buffer = m_buffer;
	allocation.offset = position;
	allocation.data = m_persistent ? m_mapping + position : m_staging.data() + (position - m_slot * m_slotSize);
	return allocation;
}

void GLESStreamBuffer::retire(u64 lastFrame) {

	Retired retired;
	retired.buffer = m_buffer;
	retired.lastFrame = lastFrame;
	// reservations made in it may still be written this frame (markWritten())
	retired.persistent = m_persistent;
	retired.staging = std::move(m_staging);
	retired.stagingStart = m_slot * m_slotSize;
	m_staging = std::vector<char>();
	m_retired.push_back(std::move(retired));
	m_buffer = GL_NONE;
	m_mapping = nullptr;
}

void GLESStreamBuffer::renew() {

	// Nothing of this frame is in the buffer yet: the frames that wrote its slots read it
	u64 lastFrame = 0;
	for(size_t i = 0; i < SlotCount; i++) {
		if(m_slotWritten[i]) {
			lastFrame = std::max(lastFrame, m_slotFrame[i]);
		}
	}
	const u64 busyFrame = m_slotFrame[m_slot];
	const size_t slotSize = m_slotSize;
	retire(lastFrame);

	if(!createBuffer(slotSize)) {
		LogError << "GLES " << m_name << " stream: could not create a buffer of " << (slotSize * SlotCount / 1024)
		         << " KiB";
		return;
	}

	// (the first times and then now and again: a GPU that stays behind would fill the log)
	m_renewed++;
	if(m_renewed <= 4 || (m_renewed & (m_renewed - 1)) == 0) {
		LogInfo << "GLES " << m_name << " stream: the GPU is not done with frame " << busyFrame << " at frame "
		        << m_frame << ", a new buffer instead of a wait (" << m_renewed << " so far)";
	}
}

void GLESStreamBuffer::grow(size_t bytes) {

	// What the frame wrote so far stays where the draws read it
	flush();

	retire(m_frame);

	const size_t slotSize = std::max(m_slotSize * 2, alignUp(bytes, m_alignment) * 2);
	if(!createBuffer(slotSize)) {
		LogError << "GLES " << m_name << " stream: could not create a buffer of " << (slotSize * SlotCount / 1024)
		         << " KiB";
		return;
	}
	m_used = false;

	LogInfo << "GLES " << m_name << " stream: a frame needed more, " << SlotCount << " slots of "
	        << (m_slotSize / 1024) << " KiB now";
}

void GLESStreamBuffer::markWritten(GLuint buffer, size_t offset, size_t bytes) {
	
	if(bytes == 0) {
		return;
	}
	
	if(buffer == m_buffer) {
		if(m_dirtyEnd <= m_dirtyBegin) {
			m_dirtyBegin = offset;
			m_dirtyEnd = offset + bytes;
		} else {
			m_dirtyBegin = std::min(m_dirtyBegin, offset);
			m_dirtyEnd = std::max(m_dirtyEnd, offset + bytes);
		}
		return;
	}
	
	for(const Retired & retired : m_retired) {
		if(retired.buffer == buffer) {
			writeRetired(retired, offset, bytes);
			return;
		}
	}
	arx_unreachable();
}

void GLESStreamBuffer::flushPending() {
	
	arx_assert(m_dirtyEnd > m_dirtyBegin);
	const size_t offset = m_dirtyBegin;
	const size_t length = m_dirtyEnd - m_dirtyBegin;
	m_dirtyBegin = m_dirtyEnd = 0;
	
	bindCopy(m_buffer);
	if(m_persistent) {
		glFlushMappedBufferRange(GL_COPY_WRITE_BUFFER, GLintptr(offset), GLsizeiptr(length));
	} else {
		// No GL_MAP_INVALIDATE_*: some Mali drivers ghost the buffer for them. The fence of the slot already
		// guarantees that no queued draw reads these bytes.
		void * destination = glMapBufferRange(GL_COPY_WRITE_BUFFER, GLintptr(offset), GLsizeiptr(length),
		                                      GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
		const char * source = m_staging.data() + (offset - m_slot * m_slotSize);
		if(destination) {
			std::memcpy(destination, source, length);
			glUnmapBuffer(GL_COPY_WRITE_BUFFER);
		} else {
			glBufferSubData(GL_COPY_WRITE_BUFFER, GLintptr(offset), GLsizeiptr(length), source);
		}
	}
}

void GLESStreamBuffer::writeRetired(const Retired & retired, size_t offset, size_t bytes) {
	
	bindCopy(retired.buffer);
	if(retired.persistent) {
		glFlushMappedBufferRange(GL_COPY_WRITE_BUFFER, GLintptr(offset), GLsizeiptr(bytes));
		return;
	}
	const char * source = retired.staging.data() + (offset - retired.stagingStart);
	void * destination = glMapBufferRange(GL_COPY_WRITE_BUFFER, GLintptr(offset), GLsizeiptr(bytes),
	                                      GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
	if(destination) {
		std::memcpy(destination, source, bytes);
		glUnmapBuffer(GL_COPY_WRITE_BUFFER);
	} else {
		glBufferSubData(GL_COPY_WRITE_BUFFER, GLintptr(offset), GLsizeiptr(bytes), source);
	}
}

#endif // ANDROID
