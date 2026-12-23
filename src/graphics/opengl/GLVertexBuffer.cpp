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

#include "graphics/opengl/GLVertexBuffer.h"

static GLArrayClientState glArrayClientState = GL_NoArray;
static const void * glArrayClientStateRef = nullptr;
#ifdef ANDROID
static const void * glArrayClientStateOffset = nullptr;
static GLuint glBoundIndexBuffer = GL_NONE;
//! Enabled vertex attribute arrays, one bit per GLESVertexAttribute
static u32 glEnabledVertexAttributes = 0;
#else
static int glArrayClientStateTexCount = 1;
#endif
static GLuint glBoundBuffer = GL_NONE;

#ifdef ANDROID

/*
 * OpenGL ES 3.2 feature level: one vertex array object per vertex layout. The formats of its attributes
 * are set once with vertex attrib binding (glVertexAttribFormat, glVertexAttribBinding) and its buffer is
 * bound to the binding point (glBindVertexBuffer): changing the layout is one glBindVertexArray, changing
 * the buffer of a layout one glBindVertexBuffer, where every switch pointed each attribute again before
 * (glVertexAttribPointer, three to five calls). Indexed draws are base vertex draws on that feature level,
 * so the buffers stay bound at offset 0 and draws from the same buffer set no vertex state at all.
 * Client memory arrays keep vertex array object 0 and the pointer code: OpenGL ES 3.1+ allows neither
 * glBindVertexBuffer there nor client pointers in any other vertex array object.
 * The element array binding belongs to the vertex array object: glBoundIndexBuffer follows the bound one.
 */
namespace {

constexpr GLuint UnknownBuffer = ~GLuint(0);

struct GLESVertexLayout {
	GLuint vao = GL_NONE;
	GLuint buffer[2] = { GL_NONE, GL_NONE }; //!< UnknownBuffer: bound again by the next draw
	GLintptr offset[2] = { 0, 0 };
	GLuint indexBuffer = GL_NONE; //!< Its element array binding while another one is bound
};

bool glesVertexLayouts = false;
GLESVertexLayout glesLayouts[GL_TexturedVertexLit + 1];
int glesBoundLayout = GL_NoArray; //!< GL_NoArray: vertex array object 0
GLuint glVertexArray0IndexBuffer = GL_NONE; //!< The element array binding of 0 while a layout is bound

void bindGLESVertexArray(int layout) {
	if(layout == glesBoundLayout) {
		return;
	}
	if(glesBoundLayout == GL_NoArray) {
		glVertexArray0IndexBuffer = glBoundIndexBuffer;
	} else {
		glesLayouts[glesBoundLayout].indexBuffer = glBoundIndexBuffer;
	}
	glBindVertexArray(layout == GL_NoArray ? GL_NONE : glesLayouts[layout].vao);
	glesBoundLayout = layout;
	glBoundIndexBuffer = (layout == GL_NoArray) ? glVertexArray0IndexBuffer : glesLayouts[layout].indexBuffer;
}

void formatGLESAttribute(GLESVertexAttribute attribute, GLint size, GLenum type, GLboolean normalized,
                         size_t offset, GLuint binding) {
	glVertexAttribFormat(attribute, size, type, normalized, GLuint(offset));
	glVertexAttribBinding(attribute, binding);
	glEnableVertexAttribArray(attribute);
}

void formatGLESIntegerAttribute(GLESVertexAttribute attribute, GLint size, GLenum type, size_t offset,
                                GLuint binding) {
	glVertexAttribIFormat(attribute, size, type, GLuint(offset));
	glVertexAttribBinding(attribute, binding);
	glEnableVertexAttribArray(attribute);
}

//! The layouts of setVertexArray() and drawLitTriangles(), as their attribute pointers give them
bool createGLESVertexLayout(int type) {
	GLESVertexLayout & layout = glesLayouts[type];
	glGenVertexArrays(1, &layout.vao);
	if(layout.vao == GL_NONE) {
		return false;
	}
	layout.buffer[0] = layout.buffer[1] = GL_NONE;
	layout.offset[0] = layout.offset[1] = 0;
	layout.indexBuffer = GL_NONE;
	bindGLESVertexArray(type);
	switch(type) {
		case GL_TexturedVertex:
		case GL_TexturedVertexLit: {
			// p and w together
			formatGLESAttribute(GLESAttributePosition, 4, GL_FLOAT, GL_FALSE, offsetof(TexturedVertex, p), 0);
			formatGLESAttribute(GLESAttributeColor, 4, GL_UNSIGNED_BYTE, GL_TRUE, offsetof(TexturedVertex, color), 0);
			formatGLESAttribute(GLESAttributeTexCoord0, 2, GL_FLOAT, GL_FALSE, offsetof(TexturedVertex, uv), 0);
			if(type == GL_TexturedVertexLit) {
				formatGLESAttribute(GLESAttributeNormal, 3, GL_FLOAT, GL_FALSE,
				                    offsetof(TexturedVertexLighting, normal), 1);
				formatGLESAttribute(GLESAttributeWorldPosition, 3, GL_FLOAT, GL_FALSE,
				                    offsetof(TexturedVertexLighting, position), 1);
				formatGLESIntegerAttribute(GLESAttributeLightSet, 1, GL_UNSIGNED_INT,
				                           offsetof(TexturedVertexLighting, lightSet), 1);
			}
			break;
		}
		case GL_SMY_VERTEX: {
			// The normal and world position are read by the lighting programs only
			formatGLESAttribute(GLESAttributePosition, 3, GL_FLOAT, GL_FALSE, offsetof(SMY_VERTEX, p), 0);
			formatGLESAttribute(GLESAttributeColor, 4, GL_UNSIGNED_BYTE, GL_TRUE, offsetof(SMY_VERTEX, color), 0);
			formatGLESAttribute(GLESAttributeTexCoord0, 2, GL_FLOAT, GL_FALSE, offsetof(SMY_VERTEX, uv), 0);
			formatGLESAttribute(GLESAttributeNormal, 3, GL_FLOAT, GL_FALSE, offsetof(SMY_VERTEX, n), 0);
			formatGLESAttribute(GLESAttributeWorldPosition, 3, GL_FLOAT, GL_FALSE, offsetof(SMY_VERTEX, p), 0);
			formatGLESAttribute(GLESAttributeTile, 2, GL_FLOAT, GL_FALSE, offsetof(SMY_VERTEX, tile), 0);
			break;
		}
		case GL_SMY_VERTEX3: {
			formatGLESAttribute(GLESAttributePosition, 3, GL_FLOAT, GL_FALSE, offsetof(SMY_VERTEX3, p), 0);
			formatGLESAttribute(GLESAttributeColor, 4, GL_UNSIGNED_BYTE, GL_TRUE, offsetof(SMY_VERTEX3, color), 0);
			for(size_t i = 0; i < 3; i++) {
				formatGLESAttribute(GLESVertexAttribute(GLESAttributeTexCoord0 + i), 2, GL_FLOAT, GL_FALSE,
				                    offsetof(SMY_VERTEX3, uv) + i * sizeof(Vec2f), 0);
			}
			break;
		}
		default: arx_unreachable();
	}
	return true;
}

size_t glesVertexStride(int type) {
	switch(type) {
		case GL_TexturedVertex: return sizeof(TexturedVertex);
		case GL_SMY_VERTEX: return sizeof(SMY_VERTEX);
		default: arx_assert(type == GL_SMY_VERTEX3); return sizeof(SMY_VERTEX3);
	}
}

//! The layout's vertex array object, made on first use; false: none, vertex array object 0 is bound
bool useGLESVertexLayout(int type) {
	if(glesLayouts[type].vao == GL_NONE && !createGLESVertexLayout(type)) {
		LogWarning << "Could not create a vertex array object, attribute pointers from now on";
		glesVertexLayouts = false;
		bindGLESVertexArray(GL_NoArray);
		return false;
	}
	bindGLESVertexArray(type);
	return true;
}

void bindGLESVertexBuffer(GLESVertexLayout & layout, GLuint binding, GLuint buffer, GLintptr offset, size_t stride) {
	if(layout.buffer[binding] != buffer || layout.offset[binding] != offset) {
		glBindVertexBuffer(binding, buffer, offset, GLsizei(stride));
		layout.buffer[binding] = buffer;
		layout.offset[binding] = offset;
	}
}

} // anonymous namespace

void setGLESVertexLayouts(bool enabled) {
	glesVertexLayouts = enabled && glGenVertexArrays && glDeleteVertexArrays && glBindVertexArray
	                    && glVertexAttribFormat && glVertexAttribIFormat && glVertexAttribBinding
	                    && glBindVertexBuffer;
	LogInfo << "GLES vertex layouts: "
	        << (glesVertexLayouts ? "vertex array objects with vertex attrib binding (OpenGL ES 3.2)"
	                              : "attribute pointers");
}

void forgetGLESVertexLayouts() {
	for(GLESVertexLayout & layout : glesLayouts) {
		layout = GLESVertexLayout();
	}
	glesBoundLayout = GL_NoArray;
	glVertexArray0IndexBuffer = GL_NONE;
	glesVertexLayouts = false;
}

void destroyGLESVertexLayouts() {
	bindGLESVertexArray(GL_NoArray);
	for(GLESVertexLayout & layout : glesLayouts) {
		if(layout.vao != GL_NONE) {
			glDeleteVertexArrays(1, &layout.vao);
		}
	}
	GLuint indexBuffer = glBoundIndexBuffer;
	forgetGLESVertexLayouts();
	glBoundIndexBuffer = indexBuffer;
}

bool bindGLESVertexLayout(int type, const void * vertices) {
	if(!glesVertexLayouts || glBoundBuffer == GL_NONE) {
		// Client memory: pointers in vertex array object 0
		bindGLESVertexArray(GL_NoArray);
		return false;
	}
	arx_assert(type == GL_TexturedVertex || type == GL_SMY_VERTEX || type == GL_SMY_VERTEX3);
	if(!useGLESVertexLayout(type)) {
		return false;
	}
	const GLintptr offset = GLintptr(reinterpret_cast<std::uintptr_t>(vertices));
	bindGLESVertexBuffer(glesLayouts[type], 0, glBoundBuffer, offset, glesVertexStride(type));
	return true;
}

bool bindGLESLitVertexLayout(GLuint vertices, size_t verticesOffset, GLuint lighting, size_t lightingOffset) {
	if(!glesVertexLayouts || vertices == GL_NONE || lighting == GL_NONE) {
		bindGLESVertexArray(GL_NoArray);
		return false;
	}
	if(!useGLESVertexLayout(GL_TexturedVertexLit)) {
		return false;
	}
	GLESVertexLayout & layout = glesLayouts[GL_TexturedVertexLit];
	bindGLESVertexBuffer(layout, 0, vertices, GLintptr(verticesOffset), sizeof(TexturedVertex));
	bindGLESVertexBuffer(layout, 1, lighting, GLintptr(lightingOffset), sizeof(TexturedVertexLighting));
	return true;
}

void resetVertexArrayState() {
	bindGLESVertexArray(GL_NoArray);
	glArrayClientState = GL_NoArray;
	glArrayClientStateRef = nullptr;
	glArrayClientStateOffset = nullptr;
	glBoundBuffer = GL_NONE;
	glBoundIndexBuffer = GL_NONE;
	glBindBuffer(GL_ARRAY_BUFFER, GL_NONE);
	glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, GL_NONE);
	// A recreated context or the MSAA copy may have left any array enabled
	for(GLuint attribute = 0; attribute < GLESAttributeCount; ++attribute) {
		glDisableVertexAttribArray(attribute);
	}
	glEnabledVertexAttributes = 0;
}

//! Enable exactly the vertex attribute arrays in mask, only changing what differs
static void setEnabledVertexAttributes(u32 mask) {
	u32 changed = mask ^ glEnabledVertexAttributes;
	for(GLuint attribute = 0; changed != 0; ++attribute, changed >>= 1) {
		if(changed & 1) {
			if(mask & (u32(1) << attribute)) {
				glEnableVertexAttribArray(attribute);
			} else {
				glDisableVertexAttribArray(attribute);
			}
		}
	}
	glEnabledVertexAttributes = mask;
}

void bindIndexBuffer(GLuint buffer) {
	if(buffer != glBoundIndexBuffer) {
		glBoundIndexBuffer = buffer;
		glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, buffer);
	}
}

void unbindIndexBuffer(GLuint buffer) {
	if(buffer == glBoundIndexBuffer) {
		bindIndexBuffer(GL_NONE);
	}
	// Deleting a buffer detaches it from the bound vertex array object only: the others keep it
	// under a name that may come back
	if(glesBoundLayout != GL_NoArray && glVertexArray0IndexBuffer == buffer) {
		glVertexArray0IndexBuffer = UnknownBuffer;
	}
	for(int layout = GL_TexturedVertex; layout <= GL_TexturedVertexLit; layout++) {
		if(layout != glesBoundLayout && glesLayouts[layout].indexBuffer == buffer) {
			glesLayouts[layout].indexBuffer = UnknownBuffer;
		}
	}
}
#endif

std::vector<GLushort> glShortIndexBuffer;
std::vector<GLuint> glIntIndexBuffer;

void setVertexArrayTexCoord(int index, const void * coord, size_t stride) {
#ifdef ANDROID
	// The array is enabled by switchVertexArray()
	glVertexAttribPointer(GLuint(GLESAttributeTexCoord0 + index), 2, GL_FLOAT, GL_FALSE, GLsizei(stride), coord);
#else
	glClientActiveTexture(GL_TEXTURE0 + index);
	if(index > 0) glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	glTexCoordPointer(2, GL_FLOAT, stride, coord);
#endif
}

bool switchVertexArray(GLArrayClientState type, const void * ref, int texcount, const void * vertexOffset,
                       u32 extraAttributes) {

#ifdef ANDROID
	// The pointers below are those of vertex array object 0
	bindGLESVertexArray(GL_NoArray);
	// A VBO can be reused with different base offsets for indexed draws.
	// Skip redundant pointer setup only when both the buffer and its base
	// offset are unchanged.
	if(glArrayClientState == type && glArrayClientStateRef == ref
	   && glArrayClientStateOffset == vertexOffset) {
		return false;
	}

	// Arrays the layout does not use are disabled: an enabled array keeps pointing into
	// its buffer, which may be deleted or orphaned.
	arx_assert(texcount >= 1 && texcount <= 3);
	u32 mask = glesAttributeBit(GLESAttributePosition) | glesAttributeBit(GLESAttributeColor);
	for(int i = 0; i < texcount; i++) {
		mask |= glesAttributeBit(GLESVertexAttribute(GLESAttributeTexCoord0 + i));
	}
	setEnabledVertexAttributes(mask | extraAttributes);
#else
	ARX_UNUSED(vertexOffset);
	ARX_UNUSED(extraAttributes);
	if(glArrayClientState == type && glArrayClientStateRef == ref) {
		return false;
	}

	if(glArrayClientState != type) {
		arx_assert(texcount >= 1);
		for(int i = texcount; i < glArrayClientStateTexCount; i++) {
			glClientActiveTexture(GL_TEXTURE0 + i);
			glDisableClientState(GL_TEXTURE_COORD_ARRAY);
		}
		glArrayClientStateTexCount = texcount;
	}
#endif

	glArrayClientState = type;
	glArrayClientStateRef = ref;
#ifdef ANDROID
	glArrayClientStateOffset = vertexOffset;
#endif

	return true;
}

void clearVertexArray(const void * ref) {
	if(glArrayClientStateRef == ref) {
		glArrayClientStateRef = nullptr;
	}
}

void bindBuffer(GLuint buffer) {
	if(buffer != glBoundBuffer) {
		glBoundBuffer = buffer;
		glBindBuffer(GL_ARRAY_BUFFER, glBoundBuffer);
	}
}

void unbindBuffer(GLuint buffer) {
	if(buffer == glBoundBuffer) {
		bindBuffer(GL_NONE);
	}
#ifdef ANDROID
	// See unbindIndexBuffer(): no layout may take the name for what is bound
	for(GLESVertexLayout & layout : glesLayouts) {
		for(GLuint & bound : layout.buffer) {
			if(bound == buffer) {
				bound = UnknownBuffer;
			}
		}
	}
#endif
}
