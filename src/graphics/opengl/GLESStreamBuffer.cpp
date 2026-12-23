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

void GLESStreamBuffer::deleteFence(GLsync & fence) {
	if(fence) {
		glDeleteSync(fence);
		fence = nullptr;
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
	        << ", a fence a slot";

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

	for(GLsync & fence : m_fences) {
		fence = nullptr;
	}
	m_head = m_slot * m_slotSize;
	m_dirtyBegin = m_dirtyEnd = 0;

	return true;
}

void GLESStreamBuffer::destroy() {

	if(m_buffer != GL_NONE) {
		for(GLsync & fence : m_fences) {
			deleteFence(fence);
		}
		deleteStreamBuffer(m_buffer);
	}
	for(Retired & retired : m_retired) {
		deleteFence(retired.fence);
		for(GLsync & fence : retired.slotFences) {
			deleteFence(fence);
		}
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
	for(GLsync & fence : m_fences) {
		fence = nullptr;
	}
	m_retired.clear();
	m_staging.clear();
	m_slotSize = 0;
	m_head = 0;
	m_dirtyBegin = m_dirtyEnd = 0;
	m_used = false;
	s_copyBound = GL_NONE;
}

void GLESStreamBuffer::beginFrame(u64 frame) {

	if(m_buffer == GL_NONE) {
		return;
	}

	m_slot = size_t(frame % SlotCount);

	// Fenced SlotCount frames ago and submitted by the swaps since: no flush bit
	if(GLsync fence = m_fences[m_slot]) {
		while(true) {
			const GLenum result = glClientWaitSync(fence, 0, 1000000000ull);
			if(result != GL_TIMEOUT_EXPIRED) {
				break;
			}
		}
		deleteFence(m_fences[m_slot]);
	}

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
		arx_assert(!m_fences[m_slot]);
		m_fences[m_slot] = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
		m_used = false;
	}

	// Buffers left behind this frame get a fence after their last use; those whose fence passed go
	for(Retired & retired : m_retired) {
		if(!retired.fence) {
			retired.fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
		}
	}
	for(size_t i = 0; i < m_retired.size();) {
		Retired & retired = m_retired[i];
		GLint status = GL_UNSIGNALED;
		GLsizei length = 0;
		glGetSynciv(retired.fence, GL_SYNC_STATUS, 1, &length, &status);
		if(status != GL_SIGNALED) {
			i++;
			continue;
		}
		deleteFence(retired.fence);
		for(GLsync & fence : retired.slotFences) {
			deleteFence(fence);
		}
		deleteStreamBuffer(retired.buffer);
		m_retired.erase(m_retired.begin() + std::ptrdiff_t(i));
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

void GLESStreamBuffer::grow(size_t bytes) {

	// What the frame wrote so far stays where the draws read it
	flush();

	Retired retired;
	retired.buffer = m_buffer;
	for(size_t i = 0; i < SlotCount; i++) {
		retired.slotFences[i] = m_fences[i];
		m_fences[i] = nullptr;
	}
	// reservations made in it may still be written this frame (markWritten())
	retired.persistent = m_persistent;
	retired.staging = std::move(m_staging);
	retired.stagingStart = m_slot * m_slotSize;
	m_staging = std::vector<char>();
	m_retired.push_back(std::move(retired));
	m_buffer = GL_NONE;
	m_mapping = nullptr;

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
