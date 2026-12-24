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

#include "graphics/opengl/OpenGLRenderer.h"

#include <cmath>
#include <cstring>
#include <algorithm>
#include <limits>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#ifdef ANDROID
#include <cstdio>
#include <dirent.h>
#include <sys/stat.h>
#endif

#include <glm/gtc/type_ptr.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include "platform/Platform.h"
#include "Configure.h"

#if ARX_HAVE_EPOXY && ARX_PLATFORM == ARX_PLATFORM_WIN32
#include <epoxy/wgl.h>
#endif

#include <boost/algorithm/string/predicate.hpp>

#include "core/Application.h"
#include "core/Config.h"
#include "gui/Credits.h"
#include "graphics/opengl/GLDebug.h"
#include "graphics/opengl/GLTexture.h"
#include "graphics/opengl/GLTextureStage.h"
#include "graphics/opengl/GLVertexBuffer.h"
#include "io/log/Logger.h"
#include "platform/CrashHandler.h"
#include "window/RenderWindow.h"

#ifdef ANDROID
#include "AngleShaderCache.h"
#include "WindowRead.h"

namespace {

//! Lights in one light set: their indices are packed into two uvec4 (see GLESLightSet)
const size_t glesMaxLightSetSize = 32;

//! Lights per scene render: light indices are 8 bits
const size_t glesMaxLights = 256;

//! Light sets per scene render, the uniform block size of the device may allow less
const size_t glesMaxLightSets = 1024;

//! Uniform buffer binding points of the ArxLights and ArxLightSets blocks
const GLuint glesLightBinding = 0;
const GLuint glesLightSetBinding = 1;

//! Vertices in each drawLitTriangles() streaming buffer
const size_t glesLitVertexCapacity = 3 * 8192;

} // anonymous namespace
#endif


OpenGLRenderer::OpenGLRenderer()
	: maxTextureStage(0)
	, m_maximumAnisotropy(1.f)
	, m_maximumSupportedAnisotropy(1.f)
	, m_glsampleShading(false)
	, m_glalphaToCoverage(false)
	, m_glalphaFunc(0.f)
	, m_glblendSrc(GL_ONE)
	, m_glblendDst(GL_ZERO)
	, m_MSAALevel(0)
	, m_hasMSAA(false)
	, m_hasTextureNPOT(false)
	, m_hasSizedTextureFormats(false)
	, m_hasIntensityTextures(false)
	, m_hasBGRTextureTransfer(false)
	, m_hasTextureASTC(false)
	, m_hasMapBuffer(false)
	, m_hasMapBufferRange(false)
	, m_hasBufferStorage(false)
	, m_hasBufferUsageStream(false)
	, m_hasDrawRangeElements(false)
	, m_hasDrawElementsBaseVertex(false)
	, m_hasClearDepthf(false)
	, m_hasVertexFogCoordinate(false)
	, m_hasSampleShading(false)
	, m_hasFogx(false)
	, m_hasFogDistanceMode(false)
	, m_currentTransform(GL_UnsetTransform)
	, m_projection(1.f)
	, m_view(1.f)
{ }

OpenGLRenderer::~OpenGLRenderer() {
	
	if(isInitialized()) {
		shutdown();
	}
	
	// TODO textures must be destructed before OpenGLRenderer or not at all
	
}

void OpenGLRenderer::initialize() {
	
	#if !defined(ANDROID) && ARX_HAVE_EPOXY
	
	#if ARX_PLATFORM == ARX_PLATFORM_WIN32
	epoxy_handle_external_wglMakeCurrent();
	#endif
	
	#elif !defined(ANDROID) && ARX_HAVE_GLEW
	
	if(glewInit() != GLEW_OK) {
		LogError << "GLEW init failed";
		return;
	}
	
	const GLubyte * glewVersion = glewGetString(GLEW_VERSION);
	LogInfo << "Using GLEW " << glewVersion;
	CrashHandler::setVariable("GLEW version", glewVersion);
	
	#endif
	
	OpenGLInfo gl;
#ifdef ANDROID
	// OpenGL ES 3.2 only (GLSL ES 3.20, vertex attrib binding, base vertex draws, sample shading, ASTC):
	// the window asks for nothing older (SDL2Window::initialize())
	if(!gl.isES() || !gl.is(3, 2)) {
		LogError << "OpenGL ES 3.2 required, the context is " << gl.versionString();
	}
	LogInfo << "OpenGL ES feature level: 3.2";
	// A failed allocation frees the texture caches first, see GLTexture.cpp.
	installTextureMemoryNewHandler();
#endif
	
	LogInfo << "Using OpenGL " << gl.versionString();
	CrashHandler::setVariable("OpenGL version", gl.versionString());
	
	LogInfo << " ├─ Vendor: " << gl.vendor();
	CrashHandler::setVariable("OpenGL vendor", gl.vendor());
	
	LogInfo << " ├─ Device: " << gl.renderer();
	CrashHandler::setVariable("OpenGL device", gl.renderer());
	
	#if !defined(ANDROID) && (defined(GL_CONTEXT_FLAG_DEBUG_BIT) || defined(GL_CONTEXT_FLAG_NO_ERROR_BIT))
	if(gl.isES() ? gl.is(3, 2) : gl.is(3, 0)) {
		GLint flags = 0;
		glGetIntegerv(GL_CONTEXT_FLAGS, &flags);
		#ifdef GL_CONTEXT_FLAG_DEBUG_BIT
		if(flags & GL_CONTEXT_FLAG_DEBUG_BIT) {
			LogInfo << " ├─ Context type: debug";
		}
		#endif
		#ifdef GL_CONTEXT_FLAG_NO_ERROR_BIT
		if(flags & GL_CONTEXT_FLAG_NO_ERROR_BIT) {
			LogInfo << " ├─ Context type: no error";
		}
		#endif
	}
	#endif
	
	u64 totalVRAM = 0, freeVRAM = 0;
	{
		#ifdef GL_NVX_gpu_memory_info
		if(gl.has("GL_NVX_gpu_memory_info")) {
			// Implemented by the NVIDIA blob and radeon drivers in newer Mesa
			GLint tmp = 0;
			glGetIntegerv(GL_GPU_MEMORY_INFO_DEDICATED_VIDMEM_NVX, &tmp);
			totalVRAM = u64(tmp) * 1024;
			glGetIntegerv(GL_GPU_MEMORY_INFO_CURRENT_AVAILABLE_VIDMEM_NVX, &tmp);
			freeVRAM = u64(tmp) * 1024;
		}
		#endif
		#if defined(GL_NVX_gpu_memory_info) && defined(GL_ATI_meminfo)
		else
		#endif
		#ifdef GL_ATI_meminfo
		if(gl.has("GL_ATI_meminfo")) {
			// Implemented by the AMD blob and radeon drivers in newer Mesa
			GLint info[4];
			glGetIntegerv(GL_VBO_FREE_MEMORY_ATI, info);
			freeVRAM = u64(info[0]) * 1024;
			glGetIntegerv(GL_TEXTURE_FREE_MEMORY_ATI, info);
			freeVRAM = std::max(freeVRAM, u64(info[0]) * 1024);
		}
		#endif
		/*
		 * There is also GLX_MESA_query_renderer but being a GLX extension it's too
		 * annoying to use here.
		 */
	}
	{
		std::ostringstream oss;
		if(totalVRAM == 0 && freeVRAM == 0) {
			oss << "(unknown)";
		} else {
			if(totalVRAM != 0) {
				oss << (totalVRAM / 1024 / 1024) << " MiB";
				CrashHandler::setVariable("VRAM size", totalVRAM);
			}
			if(totalVRAM != 0 && freeVRAM != 0) {
				oss << ", ";
			}
			if(freeVRAM != 0) {
				oss << (freeVRAM / 1024 / 1024) << " MiB free";
				CrashHandler::setVariable("VRAM available", freeVRAM);
			}
		}
		LogInfo << " └─ VRAM: " << oss.str();
	}
	
	if(boost::starts_with(gl.versionString(), "ES-CL ")) {
		LogError << "OpenGL ES common lite profile detected but arx requires floating point functionality";
	}
	
	{
		std::ostringstream oss;
		#if ARX_HAVE_EPOXY
		oss << "libepoxy\n";
		#elif ARX_HAVE_GLEW
		oss << "GLEW " << glewVersion << '\n';
		#endif
		const char * start = gl.versionString();
		while(*start == ' ') {
			start++;
		}
		const char * end = start;
		while(*end != '\0' && *end != ' ') {
			end++;
		}
		oss << "OpenGL ";
		oss.write(start, end - start);
		credits::setLibraryCredits("graphics", oss.str());
	}
	
	gldebug::initialize(gl);
	
	if(gl.isES()) {
#ifndef ANDROID
		if(!gl.is(2, 0)) {
			LogError << "OpenGL ES 2.0 or newer required";
		}
#endif
	} else {
		#if ARX_HAVE_EPOXY
		if(!gl.is(1, 4) || !gl.has("GL_ARB_vertex_buffer_object", 1, 5)) {
			LogError << "OpenGL version 1.5 or newer or 1.4 + GL_ARB_vertex_buffer_object required";
		}
		#else
		if(!gl.is(1, 5)) {
			LogError << "OpenGL version 1.5 or newer required";
		}
		#endif
	}
	
	if(gl.isES()) {
#ifdef ANDROID
		m_hasTextureNPOT = true; // OpenGL ES 3.0 core
#else
		m_hasTextureNPOT = gl.is(3, 0) || gl.has("GL_OES_texture_npot");
#endif
		if(!m_hasTextureNPOT) {
			LogWarning << "Missing OpenGL extension GL_OES_texture_npot";
		}
#ifdef ANDROID
		m_hasSizedTextureFormats = true; // OpenGL ES 3.0 core
#else
		m_hasSizedTextureFormats = gl.has("GL_OES_required_internalformat", 3, 0);
#endif
		m_hasIntensityTextures = false;
		m_hasBGRTextureTransfer = false;
	} else {
		m_hasTextureNPOT = gl.has("GL_ARB_texture_non_power_of_two", 2, 0);
		if(!m_hasTextureNPOT) {
			LogWarning << "Missing OpenGL extension GL_ARB_texture_non_power_of_two";
		}
		m_hasSizedTextureFormats = true;
#ifndef ANDROID       
		m_hasIntensityTextures = true;
#endif        
		m_hasBGRTextureTransfer = true;
	}
	
	// ASTC LDR: core in OpenGL ES 3.2, an extension anywhere else
	m_hasTextureASTC = (gl.isES() && gl.is(3, 2)) || gl.has("GL_KHR_texture_compression_astc_ldr");
	LogInfo << "ASTC LDR textures: " << (m_hasTextureASTC ? "yes" : "no");
	
	// GL_EXT_texture_filter_anisotropic is available for both OpenGL ES and desktop OpenGL
	if(gl.has("GL_ARB_texture_filter_anisotropic", 4, 6) || gl.has("GL_EXT_texture_filter_anisotropic")) {
		GLfloat limit;
		glGetFloatv(GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT, &limit);
		m_maximumSupportedAnisotropy = limit;
		setMaxAnisotropy(float(config.video.maxAnisotropicFiltering));
	} else {
		m_maximumSupportedAnisotropy = 1.f;
	}
	
	if(gl.isES()) {
		// OES_draw_elements_base_vertex and EXT_draw_elements_base_vertex
		// are useful only when GLAD resolved their entry points from the
		// active EGL implementation (ANGLE or the native GLES driver).
		const bool hasBaseVertexExtension =
		        gl.has("GL_OES_draw_elements_base_vertex", 3, 2)
		        || gl.has("GL_EXT_draw_elements_base_vertex");
#ifdef ANDROID
		// Base vertex draws are OpenGL ES 3.2 core
		ARX_UNUSED(hasBaseVertexExtension);
		m_hasDrawElementsBaseVertex = glDrawElementsBaseVertex != nullptr && glDrawRangeElementsBaseVertex != nullptr;
		m_hasDrawRangeElements = true;
		LogInfo << "GLES indexed draws: "
		        << (m_hasDrawElementsBaseVertex ? "base vertex (OpenGL ES 3.2)" : "shifted vertex attributes");
#else
		m_hasDrawElementsBaseVertex = hasBaseVertexExtension;
		m_hasDrawRangeElements = gl.is(3, 0);
#endif
	} else {
#ifndef ANDROID       
		m_hasDrawElementsBaseVertex = gl.has("GL_ARB_draw_elements_base_vertex", 3, 2);
		if(!m_hasDrawElementsBaseVertex) {
			LogWarning << "Missing OpenGL extension GL_ARB_draw_elements_base_vertex";
		}
#else
        m_hasDrawElementsBaseVertex = gl.has("GL_ARB_draw_elements_base_vertex");
        if(!m_hasDrawElementsBaseVertex) {
            LogWarning << "Missing OpenGL extension GL_ARB_draw_elements_base_vertex";
        }
#endif        
		m_hasDrawRangeElements = true; // Introduced in OpenGL 1.2
	}
	
	if(gl.isES()) {
#ifdef ANDROID
		// OpenGL ES 3.0 core (only entry points GLAD actually resolved for this context count)
		m_hasMapBufferRange = glMapBufferRange && glUnmapBuffer && glFlushMappedBufferRange;
		if(!m_hasMapBufferRange) {
			LogError << "OpenGL ES 3.0 glMapBufferRange is missing";
		}
		// glMapBufferOES() maps a whole buffer synchronously: never used
		m_hasMapBuffer = false;
#else
		// EXT_map_buffer_range requires OpenGL ES 1.1
		m_hasMapBufferRange = gl.is(3, 0) || gl.has("GL_EXT_map_buffer_range");
		if(!m_hasMapBufferRange) {
			LogWarning << "Missing OpenGL ES extension GL_EXT_map_buffer_range";
		}
		// OES_mapbuffer requires OpenGL ES 1.1
		m_hasMapBuffer = gl.has("GL_OES_mapbuffer");
		if(!m_hasMapBuffer) {
			LogWarning << "Missing OpenGL extension GL_OES_mapbuffer";
		}
#endif
#ifdef ANDROID
		m_glesDepthFormat = GL_DEPTH_COMPONENT24;
		
		// Attachment invalidation at the end of render passes (OpenGL ES 3.0 core)
		m_hasInvalidateFramebuffer = glInvalidateFramebuffer != nullptr;

		// Multisampling with the samples resolved in tile memory:
		//  - GL_EXT_multisampled_render_to_texture renders into a single-sampled texture
		//    (native Mali, Adreno and PowerVR drivers, and ANGLE wherever it lists it),
		//  - without it a multisampled framebuffer is resolved into the window with
		//    glBlitFramebuffer().
		m_glesMaxMSAASamples = 0;
		m_glesMSAAResolveBlit = false;
		/*
		 * Under ANGLE the render-to-texture path comes first too. ANGLE pre-rotates the window
		 * whenever the device is turned from its natural orientation (a landscape game on a
		 * phone: the swapchain takes surfaceCaps.currentTransform), and its glBlitFramebuffer()
		 * becomes a resolve attachment of the open render pass only with no rotation
		 * (FramebufferVk::blit, ANGLE d107019fd6be): into a rotated window every sample is
		 * stored and resolved by a separate pass, the immediate-mode cost. Render-to-texture keeps
		 * the samples in tile memory whatever the window: ANGLE runs it on the driver's
		 * VK_EXT_multisampled_render_to_single_sampled (Mali: only that way, ANGLE never emulates
		 * it on ARM's drivers; Adreno: AndroidGraphicsLayer forces it where the driver has it), or
		 * emulates it with a transient multisampled image resolved at the end of the render pass,
		 * which costs more only when a pass is interrupted (a full-screen "unresolve" draw when it
		 * resumes) - a frame here is one cleared pass. One full-screen copy into the window follows.
		 */
		const char * glRendererName = reinterpret_cast<const char *>(glGetString(GL_RENDERER));
		const char * glVersionName = reinterpret_cast<const char *>(glGetString(GL_VERSION));
		const bool angle = (glRendererName && std::strstr(glRendererName, "ANGLE"))
		                   || (glVersionName && std::strstr(glVersionName, "ANGLE"));
		const bool es3Blit = glRenderbufferStorageMultisample && glBlitFramebuffer
		                     && glGetFramebufferAttachmentParameteriv;
		if(gl.has("GL_EXT_multisampled_render_to_texture")
		   && glFramebufferTexture2DMultisampleEXT && glRenderbufferStorageMultisampleEXT) {
			GLint maxSamples = 0;
			glGetIntegerv(GL_MAX_SAMPLES_EXT, &maxSamples);
			m_glesMaxMSAASamples = std::max(0, int(maxSamples));
		} else if(es3Blit) {
			GLint maxSamples = 0;
			glGetIntegerv(GL_MAX_SAMPLES, &maxSamples);
			m_glesMaxMSAASamples = std::max(0, int(maxSamples));
			m_glesMSAAResolveBlit = true;
		}
		// Never more than 4x, whatever the driver offers (ANGLE's Vulkan backend reports 8x on
		// Mali): on a tiler every sample costs tile memory and resolve work, and 8x shrinks the
		// tiles for no visible gain.
		m_glesMaxMSAASamples = std::min(m_glesMaxMSAASamples, 4);
		if(m_glesMaxMSAASamples > 1) {
			// The blit resolve can only become a resolve attachment if the multisampled color
			// format matches the window surface, and the resolved texture of
			// GL_EXT_multisampled_render_to_texture is not blitted into RGB565 windows (see
			// createMultisampleResolveFramebuffer()): the window as attachments of the default framebuffer.
			GLint red = 0, green = 0, blue = 0, alpha = 0;
			glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_BACK, GL_FRAMEBUFFER_ATTACHMENT_RED_SIZE, &red);
			glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_BACK, GL_FRAMEBUFFER_ATTACHMENT_GREEN_SIZE, &green);
			glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_BACK, GL_FRAMEBUFFER_ATTACHMENT_BLUE_SIZE, &blue);
			glGetFramebufferAttachmentParameteriv(GL_FRAMEBUFFER, GL_BACK, GL_FRAMEBUFFER_ATTACHMENT_ALPHA_SIZE, &alpha);
			if(red == 5 && green == 6 && blue == 5 && alpha == 0) {
				m_glesWindowColorFormat = GL_RGB565;
			} else if(alpha == 0) {
				m_glesWindowColorFormat = GL_RGB8;
			} else {
				m_glesWindowColorFormat = GL_RGBA8;
			}
		}
		LogInfo << "GLES render passes" << (angle ? " (ANGLE)" : "") << ": "
		        << (m_hasInvalidateFramebuffer ? "glInvalidateFramebuffer" : "no invalidation")
		        << ", MSAA: "
		        << (m_glesMaxMSAASamples <= 1 ? "not supported"
		            : m_glesMSAAResolveBlit ? "multisampled framebuffer + glBlitFramebuffer resolve"
		            : "GL_EXT_multisampled_render_to_texture")
		        << (m_glesMaxMSAASamples > 1 && !m_glesMSAAResolveBlit && angle
		            ? (angle_msrtss_native() ? " (ANGLE: the driver's, in tile memory)"
		                                     : " (ANGLE: emulated, a transient multisampled image)")
		            : "");
		
		// Program binaries for the shader cache
		m_glesProgramBinaryFormats.clear();
		if(glGetProgramBinary && glProgramBinary && glProgramParameteri) {
			GLint count = 0;
			glGetIntegerv(GL_NUM_PROGRAM_BINARY_FORMATS, &count);
			if(count > 0) {
				m_glesProgramBinaryFormats.resize(size_t(count));
				glGetIntegerv(GL_PROGRAM_BINARY_FORMATS, m_glesProgramBinaryFormats.data());
			}
		}
		LogInfo << "GLES program binaries: "
		        << (m_glesProgramBinaryFormats.empty() ? std::string("not supported")
		            : std::to_string(m_glesProgramBinaryFormats.size()) + " format(s)");
		
		/*
		 * Dynamic lighting in the vertex shader: light data in two uniform blocks, the light set as an integer attribute and 8 vertex
		 * attributes. The default uniform block only keeps the 6 vectors the other
		 * programs use as well. The buffers are bound at offset 0, so the offset alignment
		 * does not restrict anything.
		 */
		m_glesLightingSupported = false;
		m_glesMaxLights = 0;
		m_glesMaxLightSets = 0;
		if(m_hasMapBufferRange && glBindBufferBase && glGetUniformBlockIndex
		   && glUniformBlockBinding && glGetActiveUniformBlockiv && glVertexAttribIPointer
		   && glVertexAttribI4ui) {
			GLint maxBlockSize = 0;
			GLint maxVertexBlocks = 0;
			GLint maxBindings = 0;
			GLint maxAttributes = 0;
			GLint maxVertexUniformVectors = 0;
			GLint offsetAlignment = 0;
			glGetIntegerv(GL_MAX_UNIFORM_BLOCK_SIZE, &maxBlockSize);
			glGetIntegerv(GL_MAX_VERTEX_UNIFORM_BLOCKS, &maxVertexBlocks);
			glGetIntegerv(GL_MAX_UNIFORM_BUFFER_BINDINGS, &maxBindings);
			glGetIntegerv(GL_MAX_VERTEX_ATTRIBS, &maxAttributes);
			glGetIntegerv(GL_MAX_VERTEX_UNIFORM_VECTORS, &maxVertexUniformVectors);
			glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &offsetAlignment);
			LogInfo << "GLES uniform blocks: " << maxBlockSize << " bytes, " << maxVertexBlocks
			        << " per vertex shader, " << maxBindings << " bindings, offset alignment "
			        << offsetAlignment << "; " << maxVertexUniformVectors << " vertex uniform vectors, "
			        << maxAttributes << " vertex attributes";
			const size_t blockSize = size_t(std::max(maxBlockSize, GLint(0)));
			m_glesMaxLights = std::min(glesMaxLights, blockSize / sizeof(GLESLight));
			m_glesMaxLightSets = std::min(glesMaxLightSets, blockSize / sizeof(GLESLightSet));
			// OpenGL ES 3.0 guarantees 16 KiB blocks: 256 lights and 170 light sets
			m_glesLightingSupported = maxVertexBlocks >= 2 && maxBindings >= 2
			                          && maxAttributes >= GLint(GLESAttributeCount)
			                          && maxVertexUniformVectors >= 16
			                          && m_glesMaxLights >= glesMaxLightSetSize && m_glesMaxLightSets >= 64;
		}
		if(!m_glesLightingSupported) {
			LogInfo << "GLES dynamic lighting: CPU";
		}
#endif
	} else {
#ifndef ANDROID       
		// ARB_map_buffer_range requires OpenGL 2.1
		m_hasMapBufferRange = gl.has("GL_ARB_map_buffer_range", 3, 0);
		if(!m_hasMapBufferRange) {
			LogWarning << "Missing OpenGL extension GL_ARB_map_buffer_range";
		}
#else
        m_hasMapBufferRange = gl.has("GL_ARB_map_buffer_range");
#endif        
		m_hasMapBuffer = true; // Introduced in OpenGL 1.5
	}
	
	if(gl.isES()) {
		// EXT_buffer_storage requires OpenGL ES 3.1
#ifdef ANDROID
		// The context lists it and its entry point is loaded (native drivers and ANGLE): persistent mappings with
		// explicit flushes for the streams and the dynamic vertex buffers. The mapping itself is checked where a
		// buffer is made (GLESStreamBuffer, GLESPersistentVertexBuffer), unsynchronized maps without it.
		m_hasBufferStorage = gl.has("GL_EXT_buffer_storage") && glBufferStorageEXT != nullptr;
		LogInfo << "GLES buffer storage: "
		        << (m_hasBufferStorage ? "GL_EXT_buffer_storage, persistent mappings with explicit flushes"
		                               : "not supported, unsynchronized maps");
#else
		m_hasBufferStorage = gl.has("GL_EXT_buffer_storage");
#endif
		m_hasBufferUsageStream = gl.is(2, 0);
	} else {
#ifndef ANDROID       
		m_hasBufferStorage = gl.has("GL_ARB_buffer_storage", 4, 4);
#else
        m_hasBufferStorage = false;
#endif        
		m_hasBufferUsageStream = true; // Introduced in OpenGL 1.5
	}
	
#ifndef ANDROID   
	if(gl.isES()) {
		m_hasClearDepthf = true;
	} else {
		m_hasClearDepthf = gl.has("GL_ARB_ES2_compatibility", 4, 1) || gl.has("GL_OES_single_precision");
	}
#else
    // glClearDepthf is core in OpenGL ES 2.0 and newer.
    m_hasClearDepthf = gl.isES() && gl.is(2, 0);
#endif    
	
#ifndef ANDROID   
	// Introduced in OpenGL 1.4, no extension available for OpenGL ES
	m_hasVertexFogCoordinate = !gl.isES();
#else
    m_hasVertexFogCoordinate = false;
#endif
	if(gl.isES()) {
#ifdef ANDROID
		// Per-sample shading for crisp alpha cutout antialiasing: OpenGL ES 3.2 core
		m_hasSampleShading = glMinSampleShading != nullptr;
		LogInfo << "GLES sample shading: " << (m_hasSampleShading ? "OpenGL ES 3.2" : "not supported");
#else
		m_hasSampleShading = gl.has("GL_OES_sample_shading", 3, 2);
#endif
	} else {
#ifndef ANDROID       
		#if ARX_HAVE_GLEW
		// The extension and core version have different entry points
		m_hasSampleShading = gl.has("GL_ARB_sample_shading");
		#else
		m_hasSampleShading = gl.has("GL_ARB_sample_shading", 4, 0);
        #endif
#else
        m_hasSampleShading = gl.has("GL_OES_sample_shading");
#endif        
	}
	
	if(gl.isES()) {
		m_hasFogx = true;
		m_hasFogDistanceMode = false;
	} else {
		m_hasFogx = false;
		m_hasFogDistanceMode = gl.has("GL_NV_fog_distance");
	}
}

void OpenGLRenderer::beforeResize(bool wasOrIsFullscreen) {
	
#if ARX_PLATFORM == ARX_PLATFORM_LINUX || ARX_PLATFORM == ARX_PLATFORM_BSD || ARX_PLATFORM == ARX_PLATFORM_HAIKU
	// No re-initialization needed
	ARX_UNUSED(wasOrIsFullscreen);
#else
	
	if(!isInitialized()) {
		return;
	}
	
	#if ARX_PLATFORM == ARX_PLATFORM_WIN32
	if(!wasOrIsFullscreen) {
		return;
	}
	#else
	// By default, always reinit to avoid issues on untested platforms
	ARX_UNUSED(wasOrIsFullscreen);
	#endif
	
	shutdown();
	
#endif
	
}

void OpenGLRenderer::afterResize() {
	if(!isInitialized()) {
		reinit();
	}
}

void OpenGLRenderer::reinit() {
	arx_assert(!isInitialized());
#ifdef ANDROID
	// A recreated EGL context has fresh bindings, viewport/scissor state and
	// disabled vertex attributes. Clear the renderer-side caches as well so
	// the next SetViewport/SetScissor call always reaches the new context.
	// Its vertex array objects are gone with the old one.
	forgetGLESVertexLayouts();
	resetVertexArrayState();
	setGLESVertexLayouts(true);
	viewport = Rect();
	m_scissor = Rect();
	maxTextureStage = 0;
	// The window surface is never multisampled: MSAA is done in m_glesMSAAFramebuffer,
	// which beginFrame() creates and binds. A new context starts without any of the
	// renderer's objects.
	m_MSAALevel = 0;
	m_hasMSAA = false;
	m_glesMSAAFramebuffer = 0;
	m_glesMSAAColor = 0;
	m_glesMSAAColorBuffer = 0;
	m_glesMSAADepth = 0;
	m_glesMSAASamples = 0;
	m_glesMSAASize = Vec2i(0);
	m_glesMSAAFailed = false;
	// A multisampled window surface (ArxGame: antialiasing on) needs no framebuffer of ours
	{
		glBindFramebuffer(GL_FRAMEBUFFER, GL_NONE);
		GLint sampleBuffers = 0;
		GLint samples = 0;
		glGetIntegerv(GL_SAMPLE_BUFFERS, &sampleBuffers);
		glGetIntegerv(GL_SAMPLES, &samples);
		m_glesWindowSamples = (sampleBuffers != 0 && samples > 1) ? samples : 0;
		if(m_glesWindowSamples) {
			LogInfo << "Using " << m_glesWindowSamples << "x MSAA (the window surface, resolved in tile memory: no "
			        << "render target, no copy)";
		}
	}
	m_glesMSAAResolveFramebuffer = 0;
	m_glesMSAAColorBlitVerified = false;
	m_glesMSAAColorBlitFailed = false;
	m_glesIndexRanges.clear();
	m_glesLighting = false;
	m_glesLightData = nullptr;
	m_glesLightSetData = nullptr;
	// The streams of an old context are gone with it (or with shutdown())
	m_glesVertexStream.forget();
	m_glesIndexStream.forget();
	m_glesUniformStream.forget();
	m_glesFrameFences.forget();
	m_glesWorldTransformValid = false;
	m_glesScreenTransformSize = Vec2i(0);
	m_glalphaToCoverage = false;
	glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
	m_glsampleShading = false;
	if(hasSampleShading()) {
		glDisable(GL_SAMPLE_SHADING);
		glMinSampleShading(1.f);
	}
	m_glstate.setCull(false);
	m_glstate.setFog(false);
	m_glstate.setAlphaCutout(false);
	m_glstate.setDepthTest(false);
	m_glstate.setDepthWrite(true);
	m_glstate.setDepthOffset(0);
	m_glstate.setBlend(BlendOne, BlendZero);
	m_glblendSrc = GL_ONE;
	m_glblendDst = GL_ZERO;
	glDisable(GL_CULL_FACE);
	glDisable(GL_SCISSOR_TEST);
	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_ALWAYS);
	glDepthMask(GL_TRUE);
	// ONE/ZERO is the same as no blending: keep GL_BLEND off for it (see flushState()).
	glBlendFunc(GL_ONE, GL_ZERO);
	glDisable(GL_BLEND);
	m_glesBlendEnabled = false;
	glEnable(GL_POLYGON_OFFSET_FILL);
	glPolygonOffset(0.f, 0.f);
	glActiveTexture(GL_TEXTURE0);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	GLint texunits = 1;
	glGetIntegerv(GL_MAX_TEXTURE_IMAGE_UNITS, &texunits);
	m_TextureStages.resize(size_t(std::max(1, std::min(texunits, 3))));
	for(size_t i = 0; i < m_TextureStages.size(); ++i) {
		m_TextureStages[i] = std::make_unique<GLTextureStage>(this, unsigned(i));
	}
	Clear(ColorBuffer | DepthBuffer);
	m_currentTransform = GL_UnsetTransform;
	if(!createGLESStreams()) {
		LogError << "Could not create the GLES streams";
		destroyGLESStreams();
		m_TextureStages.clear();
		resetVertexArrayState();
		return;
	}
	if(!initializeGLESProgram()) {
		LogError << "Android GLES renderer initialization failed";
		destroyGLESStreams();
		m_TextureStages.clear();
		resetVertexArrayState();
		return;
	}
	beginFrame();
#else
	m_MSAALevel = 0;
	{
		GLint buffers = 0;
		glGetIntegerv(GL_SAMPLE_BUFFERS, &buffers);
		if(buffers) {
			GLint samples = 0;
			glGetIntegerv(GL_SAMPLES, &samples);
			m_MSAALevel = samples;
		}
	}
	if(m_MSAALevel > 0) glDisable(GL_MULTISAMPLE);
	m_hasMSAA = false;
	m_glstate.setCull(false);
	if(m_hasFogx) {
		#if ARX_HAVE_EPOXY
		glFogx(GL_FOG_MODE, GL_LINEAR);
		#endif
	} else {
		glFogi(GL_FOG_MODE, GL_LINEAR);
		if(m_hasFogDistanceMode) glFogi(GL_FOG_DISTANCE_MODE_NV, GL_EYE_PLANE);
	}
	m_glstate.setFog(false);
	m_glsampleShading = false;
	m_glalphaToCoverage = false;
	glEnable(GL_ALPHA_TEST);
	m_glalphaFunc = -1.f;
#ifdef GL_VERSION_4_0
	if(hasSampleShading()) {
		#if ARX_HAVE_GLEW
		glMinSampleShadingARB(1.f);
		#else
		glMinSampleShading(1.f);
		#endif
	}
#endif
	m_glstate.setAlphaCutout(false);
	glEnable(GL_DEPTH_TEST);
	glDepthFunc(GL_ALWAYS);
	m_glstate.setDepthTest(false);
	m_glstate.setDepthWrite(true);
	glEnable(GL_POLYGON_OFFSET_FILL);
	m_glstate.setDepthOffset(0);
	glEnable(GL_BLEND);
	m_glstate.setBlend(BlendZero, BlendOne);
	m_glblendSrc = GL_ONE;
	m_glblendDst = GL_ZERO;
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	glPixelStorei(GL_PACK_ALIGNMENT, 1);
	GLint texunits = 0;
	glGetIntegerv(GL_MAX_TEXTURE_UNITS, &texunits);
	m_TextureStages.resize(texunits);
	for(size_t i = 0; i < m_TextureStages.size(); ++i) {
		m_TextureStages[i] = std::make_unique<GLTextureStage>(this, i);
	}
	Clear(ColorBuffer | DepthBuffer);
	glEnableClientState(GL_VERTEX_ARRAY);
	glEnableClientState(GL_COLOR_ARRAY);
	glClientActiveTexture(GL_TEXTURE0);
	glEnableClientState(GL_TEXTURE_COORD_ARRAY);
	m_currentTransform = GL_UnsetTransform;
	switchVertexArray(GL_NoArray, 0, 1, nullptr);
#endif
	onRendererInit();
}

void OpenGLRenderer::shutdown() {
	
	arx_assert(isInitialized());
#ifdef ANDROID
	destroySnapshot();
	destroyMultisampleFramebuffer();
	destroyGLESVertexLayouts();
	m_glesIndexRanges.clear();
	shutdownGLESProgram();
	destroyGLESStreams();
#endif
	
	onRendererShutdown();
	
	m_TextureStages.clear();
	
	m_maximumAnisotropy = 1.f;
	m_maximumSupportedAnisotropy = 1.f;
	
}

void OpenGLRenderer::enableTransform() {
#ifdef ANDROID
	m_currentTransform = GL_ModelViewProjectionTransform;
#else
	if(m_currentTransform == GL_ModelViewProjectionTransform) return;
	glMatrixMode(GL_MODELVIEW);
	glLoadMatrixf(glm::value_ptr(m_view));
	glMatrixMode(GL_PROJECTION);
	glLoadMatrixf(glm::value_ptr(m_projection));
	if(hasVertexFogCoordinate()) glFogi(GL_FOG_COORDINATE_SOURCE, GL_FRAGMENT_DEPTH);
	m_currentTransform = GL_ModelViewProjectionTransform;
#endif
}

void OpenGLRenderer::disableTransform() {
#ifdef ANDROID
	m_currentTransform = GL_NoTransform;
#else
	if(m_currentTransform == GL_NoTransform) return;
	glMatrixMode(GL_MODELVIEW);
	glLoadIdentity();
	glMatrixMode(GL_PROJECTION);
	glLoadIdentity();
	glTranslatef(-1.f, 1.f, 0.f);
	glScalef(2.f / viewport.width(), -2.f / viewport.height(), 1.f);
	glTranslatef(0.5f, 0.5f, 0.f);
	if(hasVertexFogCoordinate()) glFogi(GL_FOG_COORDINATE_SOURCE, GL_FOG_COORDINATE);
	m_currentTransform = GL_NoTransform;
#endif
}

void OpenGLRenderer::SetViewMatrix(const glm::mat4x4 & matView) {
	
	if(m_view == matView) {
		return;
	}
	
	if(m_currentTransform == GL_ModelViewProjectionTransform) {
		m_currentTransform = GL_UnsetTransform;
	}
	
	m_view = matView;
#ifdef ANDROID
	m_glesWorldTransformValid = false;
#endif
}

void OpenGLRenderer::SetProjectionMatrix(const glm::mat4x4 & matProj) {
	
	if(m_projection == matProj) {
		return;
	}
	
	if(m_currentTransform == GL_ModelViewProjectionTransform) {
		m_currentTransform = GL_UnsetTransform;
	}
	
	m_projection = matProj;
#ifdef ANDROID
	m_glesWorldTransformValid = false;
#endif
}

void OpenGLRenderer::ReleaseAllTextures() {
	for(GLTexture & texture : textures) {
		texture.destroy();
	}
}

void OpenGLRenderer::RestoreAllTextures() {
	for(GLTexture & texture : textures) {
		texture.restore();
	}
}

void OpenGLRenderer::reloadColorKeyTextures() {
	for(GLTexture & texture : textures) {
		if(texture.hasColorKey()) {
			texture.restore();
		}
	}
}

Texture * OpenGLRenderer::createTexture() {
	GLTexture * texture = new GLTexture(this);
	textures.push_back(*texture);
	return texture;
}

void OpenGLRenderer::SetViewport(const Rect & _viewport) {
	
	if(_viewport == viewport) {
		return;
	}
	
	viewport = _viewport;
	
	// TODO maybe it's better to always have the viewport cover the whole window and use glScissor instead?
	
	int height = mainApp->getWindow()->getSize().y;
	
	glViewport(viewport.left, height - viewport.bottom, viewport.width(), viewport.height());
	
	if(m_currentTransform == GL_NoTransform) {
		m_currentTransform = GL_UnsetTransform;
	}
}

void OpenGLRenderer::SetScissor(const Rect & rect) {
	
	if(m_scissor == rect) {
		return;
	}
	
	if(rect.isValid()) {
		if(!m_scissor.isValid()) {
			glEnable(GL_SCISSOR_TEST);
		}
		int height = mainApp->getWindow()->getSize().y;
		glScissor(rect.left, height - rect.bottom, rect.width(), rect.height());
	} else {
		if(m_scissor.isValid()) {
			glDisable(GL_SCISSOR_TEST);
		}
	}
	
	m_scissor = rect;
	
}

void OpenGLRenderer::Clear(BufferFlags bufferFlags, Color clearColor, float clearDepth, size_t nrects, Rect * rect) {

#ifdef ANDROID
	if(!m_glesPassStarted) {
		if(nrects == 0) {
			// A full clear before the first draw becomes the load operation of the
			// render pass: tile memory is initialized, nothing is read from memory.
			// The depth of the frame before is dead (invalidated at its end): a color clear clears
			// it too, or a frame with no draw after (the renderer's first, loading screens) loads it.
			if((bufferFlags & ColorBuffer) && !(m_glesPassCleared & GL_DEPTH_BUFFER_BIT)) {
				bufferFlags |= DepthBuffer;
			}
			if(bufferFlags & ColorBuffer) {
				m_glesPassCleared |= GL_COLOR_BUFFER_BIT;
			}
			if(bufferFlags & DepthBuffer) {
				m_glesPassCleared |= GL_DEPTH_BUFFER_BIT;
			}
		} else {
			// Partial clears keep the rest of the attachments: start the pass first.
			startRenderPass();
		}
	}
#endif

	GLbitfield buffers = 0;
	
	if(bufferFlags & ColorBuffer) {
		Color4f colorf(clearColor);
#ifdef ANDROID
		if(std::abs(m_glesGamma - 1.f) > 0.001f) {
			// The brightness curve of glesFragmentShader for the background as well: it is
			// the fog color, and without the curve it showed through the fog as a dark (or
			// light) hole wherever nothing is drawn past the far plane.
			const float invGamma = 1.f / m_glesGamma;
			colorf.r = std::pow(colorf.r, invGamma);
			colorf.g = std::pow(colorf.g, invGamma);
			colorf.b = std::pow(colorf.b, invGamma);
		}
#endif
		glClearColor(colorf.r, colorf.g, colorf.b, colorf.a);
		buffers |= GL_COLOR_BUFFER_BIT;
	}
	
	if(bufferFlags & DepthBuffer) {
		if(!m_glstate.getDepthWrite()) {
			// glClear() respects the depth mask
			glDepthMask(GL_TRUE);
			m_glstate.setDepthWrite(true);
		}
        
#ifdef ANDROID
		glClearDepthf(clearDepth);
#else
		#ifdef GL_VERSION_4_1
		if(hasClearDepthf()) {
			glClearDepthf(clearDepth);
		} else
		#endif
		{
			glClearDepth(GLclampd(clearDepth));
		}
#endif
		buffers |= GL_DEPTH_BUFFER_BIT;
	}
	
	if(nrects) {
		
		Rect scissor = m_scissor;
		
		for(size_t i = 0; i < nrects; i++) {
			
			SetScissor(rect[i]);
			
			glClear(buffers);
			
		}
		
		SetScissor(scissor);
		
	} else {
		
		if(m_scissor.isValid()) {
			glDisable(GL_SCISSOR_TEST);
		}
		
		glClear(buffers);
		
		if(m_scissor.isValid()) {
			glEnable(GL_SCISSOR_TEST);
		}
		
	}
}

void OpenGLRenderer::SetFogColor(Color color) {
#ifdef ANDROID
	m_glesFogColor = color;
#else
	Color4f colorf(color);
	GLfloat fogColor[4] = { colorf.r, colorf.g, colorf.b, colorf.a };
	glFogfv(GL_FOG_COLOR, fogColor);
#endif
}

void OpenGLRenderer::SetFogParams(float fogStart, float fogEnd) {
#ifdef ANDROID
	m_glesFogStart = fogStart;
	m_glesFogEnd = std::max(fogEnd, fogStart + 0.0001f);
#else
	glFogf(GL_FOG_START, fogStart);
	glFogf(GL_FOG_END, fogEnd);
#endif
}

void OpenGLRenderer::setGamma(float gamma) {
#ifdef ANDROID
	// The video options slider gives 0.5 (darker) to 1.5 (brighter), 1 is neutral.
	// It is applied as a gamma curve like the desktop window gamma ramp (and gl4es),
	// see glesFragmentShader.
	m_glesGamma = glm::clamp(gamma, 0.1f, 4.f);
#else
	ARX_UNUSED(gamma);
#endif
}

void OpenGLRenderer::SetAntialiasing(bool enable) {
#ifdef ANDROID
	if(m_MSAALevel <= 0 || (enable && !config.video.antialiasing) || enable == m_hasMSAA) {
		return;
	}
	m_hasMSAA = enable;
	flushState();
#else

	
	if(m_MSAALevel <= 0) {
		return;
	}
	
	if(enable && !config.video.antialiasing) {
		return;
	}
	
	if(enable == m_hasMSAA) {
		return;
	}
	
	// The state used for alpha cutouts can differ between msaa and non-msaa.
	// Clear the old flushed state.
	if(m_glstate.getAlphaCutout()) {
		bool alphaCutout = m_state.getAlphaCutout();
		m_state.setAlphaCutout(false);
		flushState();
		m_state.setAlphaCutout(alphaCutout);
	}
	
	// This is mostly useless as multisampling must be enabled/disabled at GL context creation.
	if(enable) {
		glEnable(GL_MULTISAMPLE);
	} else {
		glDisable(GL_MULTISAMPLE);
	}
	m_hasMSAA = enable;

#endif
}

#ifndef ANDROID
static const GLenum arxToGlFillMode[] = {
	GL_LINE,  // FillWireframe,
	GL_FILL,  // FillSolid
};
#endif

void OpenGLRenderer::SetFillMode(FillMode mode) {
#ifndef ANDROID
	glPolygonMode(GL_FRONT_AND_BACK, arxToGlFillMode[mode]);
#else
	ARX_UNUSED(mode);
#endif
}

void OpenGLRenderer::setMaxAnisotropy(float value) {
	
	float maxAnisotropy = glm::clamp(value, 1.f, m_maximumSupportedAnisotropy);
	if(m_maximumAnisotropy == maxAnisotropy) {
		return;
	}
	
	m_maximumAnisotropy = maxAnisotropy;
	
	for(GLTexture & texture : textures) {
		texture.updateMaxAnisotropy();
	}
	
}

Renderer::AlphaCutoutAntialising OpenGLRenderer::getMaxSupportedAlphaCutoutAntialiasing() const {
#ifdef ANDROID
	if(m_glesMaxMSAASamples <= 1) {
		return NoAlphaCutoutAA;
	}
	return hasSampleShading() ? CrispAlphaCutoutAA : FuzzyAlphaCutoutAA;
#else
	#ifdef GL_VERSION_4_0
	if(hasSampleShading()) {
		return CrispAlphaCutoutAA;
	}
	#endif
	
	return FuzzyAlphaCutoutAA;
#endif
}

template <typename Vertex>
static std::unique_ptr<VertexBuffer<Vertex>> createVertexBufferImpl(OpenGLRenderer * renderer,
                                                                    size_t capacity,
                                                                    Renderer::BufferUsage usage,
                                                                    std::string_view setting) {
#ifndef ANDROID
	bool matched = false;
	
	if(renderer->hasMapBufferRange()) {
		
		#if GL_ARB_buffer_storage && !defined(ANDROID)
		
		if(renderer->hasBufferStorage()) {
			
			if(setting.empty() || setting == "persistent-orphan") {
				if(usage != Renderer::Static) {
					return std::make_unique<GLPersistentOrphanVertexBuffer<Vertex>>(renderer, capacity, usage);
				}
				matched = true;
			}
			if(setting.empty() || setting == "persistent-x3") {
				if(usage == Renderer::Stream) {
					return std::make_unique<GLPersistentFenceVertexBuffer<Vertex, 3>>(renderer, capacity, usage, 3);
				}
				matched = true;
			}
			if(setting.empty() || setting == "persistent-x2") {
				if(usage == Renderer::Stream) {
					return std::make_unique<GLPersistentFenceVertexBuffer<Vertex, 3>>(renderer, capacity, usage, 2);
				}
				matched = true;
			}
			if(setting == "persistent-nosync") {
				if(usage != Renderer::Static) {
					return std::make_unique<GLPersistentUnsynchronizedVertexBuffer<Vertex>>(renderer, capacity, usage);
				}
				matched = true;
			}
			
		}
		
		#endif // GL_ARB_buffer_storage
		
		if(setting.empty() || setting == "maprange" || setting == "maprange+subdata") {
			return std::make_unique<GLMapRangeVertexBuffer<Vertex>>(renderer, capacity, usage);
		}
		
	}
	
	if(renderer->hasMapBuffer()) {
		
		if(setting.empty() || setting == "map" || setting == "map+subdata") {
			return std::make_unique<GLMapVertexBuffer<Vertex>>(renderer, capacity, usage);
		}
		
	}
	
	if(setting.empty() || setting == "shadow" || setting == "shadow+subdata") {
		return std::make_unique<GLShadowVertexBuffer<Vertex>>(renderer, capacity, usage);
	}
	
	static bool warned = false;
	if(!matched && !warned) {
		LogWarning << "Ignoring unsupported video.buffer_upload setting: " << setting;
		warned = true;
	}
	return createVertexBufferImpl<Vertex>(renderer, capacity, usage, std::string_view());
#else
	/*
	 * Streamed buffers (the circular buffers of effects, particles, the interface) write into the frame's vertex
	 * stream: the same four slots and fences, nothing orphaned. The others (the rooms) are mapped once,
	 * persistently, and flushed explicitly where they are written. Never glMapBufferOES() (a synchronous map of
	 * the whole buffer) nor client memory.
	 */
	ARX_UNUSED(setting);
	if(usage == Renderer::Stream) {
		return std::make_unique<GLESStreamVertexBuffer<Vertex>>(renderer, capacity);
	}
	if(renderer->hasBufferStorage()) {
		auto buffer = std::make_unique<GLESPersistentVertexBuffer<Vertex>>(renderer, capacity, usage);
		if(buffer->mapped()) {
			return buffer;
		}
	}
	return std::make_unique<GLESMapRangeVertexBuffer<Vertex>>(renderer, capacity, usage);
#endif
}

template <typename Vertex>
static std::unique_ptr<VertexBuffer<Vertex>> createVertexBufferImpl(OpenGLRenderer * renderer,
                                                                    size_t capacity,
                                                                    Renderer::BufferUsage usage) {
	return createVertexBufferImpl<Vertex>(renderer, capacity, usage, config.video.bufferUpload);
}

std::unique_ptr<VertexBuffer<TexturedVertex>> OpenGLRenderer::createVertexBufferTL(size_t capacity,
                                                                                   BufferUsage usage) {
	return createVertexBufferImpl<TexturedVertex>(this, capacity, usage);
}

std::unique_ptr<VertexBuffer<SMY_VERTEX>> OpenGLRenderer::createVertexBuffer(size_t capacity,
                                                                             BufferUsage usage) {
	return createVertexBufferImpl<SMY_VERTEX>(this, capacity, usage);
}

std::unique_ptr<VertexBuffer<SMY_VERTEX3>> OpenGLRenderer::createVertexBuffer3(size_t capacity,
                                                                               BufferUsage usage) {
	return createVertexBufferImpl<SMY_VERTEX3>(this, capacity, usage);
}

const GLenum arxToGlPrimitiveType[] = {
	GL_TRIANGLES, // TriangleList,
	GL_TRIANGLE_STRIP, // TriangleStrip,
	GL_TRIANGLE_FAN, // TriangleFan,
	GL_LINES, // LineList,
	GL_LINE_STRIP // LineStrip
};

void OpenGLRenderer::drawIndexed(Primitive primitive, const TexturedVertex * vertices, size_t nvertices, unsigned short * indices, size_t nindices) {
	
#ifdef ANDROID
	
	if(nvertices == 0 || nindices == 0) {
		return;
	}

	// The vertices go into the frame's vertex stream at a multiple of their size: the first one is the base
	// vertex of the draw, the vertex array object keeps the stream bound at 0
	const GLESStreamBuffer::Allocation allocation = m_glesVertexStream.allocate(nvertices * sizeof(TexturedVertex),
	                                                                            sizeof(TexturedVertex));
	if(!allocation.data) {
		return;
	}
	std::memcpy(allocation.data, vertices, nvertices * sizeof(TexturedVertex));

	beforeDraw<TexturedVertex>();
	bindBuffer(allocation.buffer);
	// (the key of vertex array object 0's pointers: the stream's buffer, which changes when the stream grows)
	setVertexArray(this, static_cast<const TexturedVertex *>(nullptr),
	               reinterpret_cast<const void *>(std::uintptr_t(allocation.buffer)));
	const void * indexData = streamIndices(indices, nindices);
	drawIndexedElements(primitive, indexData, nindices, allocation.offset / sizeof(TexturedVertex), nvertices);
	
#else
	
	beforeDraw<TexturedVertex>();
	
	bindBuffer(GL_NONE);
	setVertexArray(this, vertices, vertices);
	if(hasDrawRangeElements()) {
		glDrawRangeElements(arxToGlPrimitiveType[primitive], 0, nvertices - 1, nindices, GL_UNSIGNED_SHORT, indices);
	} else {
		glDrawElements(arxToGlPrimitiveType[primitive], nindices, GL_UNSIGNED_SHORT, indices);
	}
	
#endif
	
}

#ifdef ANDROID

const void * OpenGLRenderer::streamIndices(const unsigned short * indices, size_t count) {
	
	const size_t bytes = count * sizeof(unsigned short);
	
	// Indices that uploadIndexRanges() already put into the index stream
	if(!m_glesIndexRanges.empty()) {
		auto range = m_glesIndexRanges.find(indices);
		if(range != m_glesIndexRanges.end() && count <= range->second.count) {
			bindIndexBuffer(m_glesIndexRangesBuffer);
			return reinterpret_cast<const void *>(m_glesIndexRangesOffset + range->second.offset);
		}
	}

	// The frame's slot of the index stream: no queued draw reads it, nothing waits, nothing is orphaned
	const GLESStreamBuffer::Allocation allocation = m_glesIndexStream.allocate(bytes);
	if(!allocation.data) {
		bindIndexBuffer(GL_NONE);
		return indices;
	}
	std::memcpy(allocation.data, indices, bytes);
	bindIndexBuffer(allocation.buffer);

	return reinterpret_cast<const void *>(allocation.offset);
}

void OpenGLRenderer::uploadIndexRanges(const IndexRange * ranges, size_t count) {

	m_glesIndexRanges.clear();

	// Place every range, a range that starts at the same indices again replaces the shorter one
	size_t total = 0;
	for(size_t i = 0; i < count; i++) {
		const IndexRange & range = ranges[i];
		if(!range.indices || range.count == 0) {
			continue;
		}
		GLESIndexRange & entry = m_glesIndexRanges[range.indices];
		if(entry.count >= range.count) {
			continue;
		}
		entry.count = range.count;
		entry.offset = total * sizeof(unsigned short);
		total += range.count;
	}

	if(total == 0) {
		m_glesIndexRanges.clear();
		return;
	}

	// One write for all ranges into the frame's slot of the index stream
	const size_t bytes = total * sizeof(unsigned short);
	const GLESStreamBuffer::Allocation allocation = m_glesIndexStream.allocate(bytes);
	if(!allocation.data) {
		m_glesIndexRanges.clear();
		return;
	}
	char * destination = static_cast<char *>(allocation.data);
	for(const auto & range : m_glesIndexRanges) {
		std::memcpy(destination + range.second.offset, range.first, range.second.count * sizeof(unsigned short));
	}
	m_glesIndexRangesBuffer = allocation.buffer;
	m_glesIndexRangesOffset = allocation.offset;

}

void OpenGLRenderer::drawIndexedElements(Primitive primitive, const void * indices, size_t nindices,
                                         size_t baseVertex, size_t vertexCount) {
	
	if(nindices == 0) {
		return;
	}
	arx_assert(nindices <= size_t(std::numeric_limits<GLsizei>::max()));
	arx_assert(baseVertex <= size_t(std::numeric_limits<GLint>::max()));
	
	const GLenum mode = arxToGlPrimitiveType[primitive];
	const GLsizei count = GLsizei(nindices);
	
	// Passing the vertex range saves the driver from scanning the indices.
	const bool range = hasDrawRangeElements() && vertexCount > 0;
	const GLuint end = range ? GLuint(vertexCount - 1) : 0;

	flushGLESStreams();
	
	if(baseVertex != 0) {
		// Only reached when hasDrawElementsBaseVertex() is true, otherwise
		// BaseGLVertexBuffer::drawIndexed() moves the attribute pointers instead.
		arx_assert(hasDrawElementsBaseVertex());
		// OpenGL ES 3.2 core; the range is that of the indices before the base is added
		const GLint base = GLint(baseVertex);
		if(range) {
			glDrawRangeElementsBaseVertex(mode, 0, end, count, GL_UNSIGNED_SHORT, indices, base);
		} else {
			glDrawElementsBaseVertex(mode, count, GL_UNSIGNED_SHORT, indices, base);
		}
		return;
	}
	
	if(range) {
		glDrawRangeElements(mode, 0, end, count, GL_UNSIGNED_SHORT, indices);
	} else {
		glDrawElements(mode, count, GL_UNSIGNED_SHORT, indices);
	}
	
}

#endif // ANDROID

bool OpenGLRenderer::getSnapshot(Image & image) {
	
	Vec2i size = mainApp->getWindow()->getSize();
	
	image.create(size_t(size.x), size_t(size.y), Image::Format_R8G8B8);
#ifdef ANDROID
	// OpenGL ES guarantees RGBA readback only. Strip alpha after reading to keep
	// the renderer's existing RGB Image contract.
	Image rgba;
	rgba.create(size_t(size.x), size_t(size.y), Image::Format_R8G8B8A8);
	// The frame is read before endFrame(), while its framebuffer still holds it. A
	// multisampled framebuffer cannot be read: resolve it into the window first, the same
	// blit endFrame() does, which keeps the samples for it. GL_EXT_multisampled_render_to_
	// texture framebuffers are read directly, that resolves them.
	const bool resolve = m_glesMSAAResolveBlit && m_glesMSAAFramebuffer;
	if(resolve) {
		const Vec2i samples = m_glesMSAASize;
		if(m_scissor.isValid()) {
			glDisable(GL_SCISSOR_TEST);
		}
		glBindFramebuffer(GL_DRAW_FRAMEBUFFER, GL_NONE);
		glBlitFramebuffer(0, 0, samples.x, samples.y, 0, 0, samples.x, samples.y,
		                  GL_COLOR_BUFFER_BIT, GL_NEAREST);
		if(m_scissor.isValid()) {
			glEnable(GL_SCISSOR_TEST);
		}
		glBindFramebuffer(GL_READ_FRAMEBUFFER, GL_NONE);
	}
	// (a multisampled window is read through its samples resolved)
	const bool windowRead = m_glesWindowSamples > 1 && AndroidWindowReadBegin(0, 0, size.x, size.y);
	glReadPixels(0, 0, size.x, size.y, GL_RGBA, GL_UNSIGNED_BYTE, rgba.getData());
	if(windowRead) {
		AndroidWindowReadEnd();
	}
	if(resolve) {
		glBindFramebuffer(GL_FRAMEBUFFER, m_glesMSAAFramebuffer);
	}
	const unsigned char * src = rgba.getData();
	unsigned char * dst = image.getData();
	for(size_t i = 0, pixels = size_t(size.x) * size_t(size.y); i < pixels; ++i) {
		dst[0] = src[0];
		dst[1] = src[1];
		dst[2] = src[2];
		src += 4;
		dst += 3;
	}
#else
	glReadPixels(0, 0, size.x, size.y, GL_RGB, GL_UNSIGNED_BYTE, image.getData());
#endif
	
	image.flipY();
	
	return true;
}

bool OpenGLRenderer::getSnapshot(Image & image, size_t width, size_t height) {
	
#ifdef ANDROID
	// The read of requestSnapshot() with its pixels taken at once: mapping the buffer waits for the GPU, as a read
	// into memory does. For who cannot come back for the image later (nobody in the game does that: the quick save
	// and the menu ask with requestSnapshot()).
	finishSnapshot();
	if(!readSnapshot(image, width, height)) {
		return false;
	}
	completeSnapshot(true);
	return true;
#else
	// TODO handle scaling on the GPU so we don't need to download the whole image
	
	Image fullsize;
	getSnapshot(fullsize);
	
	image.resizeFrom(fullsize, width, height);
	
	return true;
#endif
}

#ifdef ANDROID

/*
 * The save thumbnail (Escape, quick save) took the frame synchronously: a read of the whole window (10 MB at
 * 2400x1080) that waited for the GPU to finish everything queued, then a copy of it without alpha and turned
 * upside down, to keep 320x200 of its pixels. Now the same read goes into a pixel pack buffer, and the thumbnail
 * takes its pixels from the mapped buffer when the GPU is done with the frame: at the start of a later frame, for
 * the menu's and for the quick save's (which is written then). The read has no fence of its own: a fence in the
 * frame of the read would have to be flushed to be waited for, the frame fences (GLESFrameFences, one after each
 * swap) say when the frame is done. The pixels are the ones Image::resizeFrom() took.
 */
bool OpenGLRenderer::readSnapshot(Image & image, size_t width, size_t height) {
	
	const Vec2i size = mainApp->getWindow()->getSize();
	if(size.x <= 0 || size.y <= 0 || width == 0 || height == 0) {
		image.create(width, height, Image::Format_R8G8B8);
		return false;
	}
	
	// The frame as getSnapshot(Image &) reads it
	const bool resolve = m_glesMSAAResolveBlit && m_glesMSAAFramebuffer;
	if(resolve) {
		const Vec2i samples = m_glesMSAASize;
		if(m_scissor.isValid()) {
			glDisable(GL_SCISSOR_TEST);
		}
		glBindFramebuffer(GL_DRAW_FRAMEBUFFER, GL_NONE);
		glBlitFramebuffer(0, 0, samples.x, samples.y, 0, 0, samples.x, samples.y,
		                  GL_COLOR_BUFFER_BIT, GL_NEAREST);
		if(m_scissor.isValid()) {
			glEnable(GL_SCISSOR_TEST);
		}
		glBindFramebuffer(GL_READ_FRAMEBUFFER, GL_NONE);
	}
	
	if(!m_snapshotBuffer) {
		glGenBuffers(1, &m_snapshotBuffer);
	}
	glBindBuffer(GL_PIXEL_PACK_BUFFER, m_snapshotBuffer);
	glBufferData(GL_PIXEL_PACK_BUFFER, GLsizeiptr(size.x) * GLsizeiptr(size.y) * 4, nullptr, GL_STREAM_READ);
	// (a multisampled window is read through its samples resolved)
	const bool windowRead = m_glesWindowSamples > 1 && AndroidWindowReadBegin(0, 0, size.x, size.y);
	glReadPixels(0, 0, size.x, size.y, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
	if(windowRead) {
		AndroidWindowReadEnd();
	}
	glBindBuffer(GL_PIXEL_PACK_BUFFER, GL_NONE);
	
	if(resolve) {
		glBindFramebuffer(GL_FRAMEBUFFER, m_glesMSAAFramebuffer);
	}
	
	m_snapshotFrame = m_glesFrame;
	m_snapshotFrameSize = size;
	m_snapshotImage = &image;
	m_snapshotImageSize = Vec2i(s32(width), s32(height));
	
	return true;
}

void OpenGLRenderer::completeSnapshot(bool now) {
	
	if(!m_snapshotImage) {
		return;
	}
	
	// The GPU is done with the frame of the read (asked after the last swap): the pixels are in the buffer.
	// Otherwise a later frame, unless they are needed now: then the map below waits for the read.
	if(!now && !m_glesFrameFences.done(m_snapshotFrame)) {
		return;
	}
	
	Image * image = m_snapshotImage;
	m_snapshotImage = nullptr;
	
	const size_t width = size_t(m_snapshotImageSize.x);
	const size_t height = size_t(m_snapshotImageSize.y);
	image->create(width, height, Image::Format_R8G8B8);
	
	const size_t frameWidth = size_t(m_snapshotFrameSize.x);
	const size_t frameHeight = size_t(m_snapshotFrameSize.y);
	glBindBuffer(GL_PIXEL_PACK_BUFFER, m_snapshotBuffer);
	const unsigned char * pixels = static_cast<const unsigned char *>(
		glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, GLsizeiptr(frameWidth * frameHeight * 4), GL_MAP_READ_BIT));
	if(pixels) {
		// Image::resizeFrom() of the frame read as RGB rows top to bottom (GL's rows go up): the same steps
		unsigned char * dest = image->getData();
		float ySource = 0.f;
		const float yDelta = float(frameHeight) / float(height);
		const float xDelta = float(frameWidth) / float(width);
		for(size_t y = 0; y < height; y++) {
			const size_t sourceRow = std::min(size_t(ySource), frameHeight - 1);
			const unsigned char * row = pixels + (frameHeight - 1 - sourceRow) * frameWidth * 4;
			float xSource = 0.f;
			for(size_t x = 0; x < width; x++) {
				const unsigned char * pixel = row + std::min(size_t(xSource), frameWidth - 1) * 4;
				dest[0] = pixel[0];
				dest[1] = pixel[1];
				dest[2] = pixel[2];
				dest += 3;
				xSource += xDelta;
			}
			ySource += yDelta;
		}
		glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
	} else {
		std::fill(image->getData(), image->getData() + width * height * 3, 0); // black, as a failed read
	}
	glBindBuffer(GL_PIXEL_PACK_BUFFER, GL_NONE);
	
	destroySnapshot();
}

void OpenGLRenderer::destroySnapshot() {
	m_snapshotImage = nullptr;
	if(m_snapshotBuffer) {
		glDeleteBuffers(1, &m_snapshotBuffer); // the frame's copy is not kept
		m_snapshotBuffer = 0;
	}
}

void OpenGLRenderer::requestSnapshot(Image & image, size_t width, size_t height) {
	if(m_snapshotImage == &image) {
		// Asked for again before its pixels were back: this frame takes the place of that one
		m_snapshotImage = nullptr;
	} else {
		finishSnapshot();
	}
	readSnapshot(image, width, height);
}

void OpenGLRenderer::finishSnapshot() {
	completeSnapshot(true);
}

#endif // ANDROID

static const GLenum arxToGlBlendFactor[] = {
	GL_ZERO, // BlendZero,
	GL_ONE, // BlendOne,
	GL_SRC_COLOR, // BlendSrcColor,
	GL_SRC_ALPHA, // BlendSrcAlpha,
	GL_ONE_MINUS_SRC_COLOR, // BlendInvSrcColor,
	GL_ONE_MINUS_SRC_ALPHA, // BlendInvSrcAlpha,
	GL_SRC_ALPHA_SATURATE, // BlendSrcAlphaSaturate,
	GL_DST_COLOR, // BlendDstColor,
	GL_DST_ALPHA, // BlendDstAlpha,
	GL_ONE_MINUS_DST_COLOR, // BlendInvDstColor,
	GL_ONE_MINUS_DST_ALPHA // BlendInvDstAlpha
};

void OpenGLRenderer::flushState() {
#ifdef ANDROID
	BlendingFactor srcFactor = m_state.getBlendSrc();
	BlendingFactor dstFactor = m_state.getBlendDst();
	// Alpha cutouts like the desktop renderer: with MSAA either per-sample shading
	// (crisp) or alpha-to-coverage (fuzzy), otherwise texels at or below alpha 0.5 are
	// discarded. Blended cutouts only discard fully transparent texels.
	const int cutoutAA = config.video.alphaCutoutAntialiasing;
	const bool useSampleShading = m_hasMSAA && hasSampleShading() && cutoutAA == int(CrispAlphaCutoutAA);
	const bool useAlphaToCoverage = m_hasMSAA && cutoutAA == int(FuzzyAlphaCutoutAA);
	bool sampleShading = false;
	bool alphaToCoverage = false;
	m_glesAlphaThreshold = 0.5f;
	if(m_state.getAlphaCutout()) {
		if(srcFactor == BlendOne && dstFactor == BlendZero) {
			if(useSampleShading) {
				sampleShading = true;
			} else if(useAlphaToCoverage) {
				alphaToCoverage = true;
				m_glesAlphaThreshold = 0.f;
			}
		} else if(srcFactor == BlendOne && dstFactor == BlendOne) {
			srcFactor = BlendSrcAlpha;
			m_glesAlphaThreshold = 0.f;
		} else if(srcFactor == BlendSrcAlpha || dstFactor == BlendInvSrcAlpha) {
			m_glesAlphaThreshold = 0.f;
		} else {
			sampleShading = useSampleShading;
		}
	}
	if(alphaToCoverage != m_glalphaToCoverage) {
		if(alphaToCoverage) glEnable(GL_SAMPLE_ALPHA_TO_COVERAGE);
		else glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
		m_glalphaToCoverage = alphaToCoverage;
	}
	if(sampleShading != m_glsampleShading) {
		if(sampleShading) glEnable(GL_SAMPLE_SHADING);
		else glDisable(GL_SAMPLE_SHADING);
		m_glsampleShading = sampleShading;
	}

	if(m_glstate != m_state) {
		if(m_glstate.getCull() != m_state.getCull()) {
			if(m_state.getCull()) glEnable(GL_CULL_FACE);
			else glDisable(GL_CULL_FACE);
		}
		if(m_glstate.getBlendSrc() != m_state.getBlendSrc()
		   || m_glstate.getBlendDst() != m_state.getBlendDst()
		   || m_glstate.getAlphaCutout() != m_state.getAlphaCutout()) {
			GLenum src = arxToGlBlendFactor[srcFactor];
			GLenum dst = arxToGlBlendFactor[dstFactor];
			// ONE/ZERO writes the fragment unchanged, so disable blending for it:
			// tiled GPUs (Mali forward pixel kill, Adreno LRZ) only treat draws with
			// blending turned off as opaque.
			const bool blend = !(src == GL_ONE && dst == GL_ZERO);
			if(blend != m_glesBlendEnabled) {
				if(blend) glEnable(GL_BLEND);
				else glDisable(GL_BLEND);
				m_glesBlendEnabled = blend;
			}
			if(blend && (m_glblendSrc != src || m_glblendDst != dst)) {
				glBlendFunc(src, dst);
				m_glblendSrc = src;
				m_glblendDst = dst;
			}
		}
		if(m_glstate.getDepthTest() != m_state.getDepthTest()) {
			glDepthFunc(m_state.getDepthTest() ? GL_LEQUAL : GL_ALWAYS);
		}
		if(m_glstate.getDepthWrite() != m_state.getDepthWrite()) {
			glDepthMask(m_state.getDepthWrite() ? GL_TRUE : GL_FALSE);
		}
		if(m_glstate.getDepthOffset() != m_state.getDepthOffset()) {
			GLfloat offset = -GLfloat(m_state.getDepthOffset());
			glPolygonOffset(offset, offset);
		}
		m_glstate = m_state;
	}
	/*
	 * A program with discard keeps tile-based GPUs from resolving depth/stencil early for the
	 * whole draw (Mali forward pixel kill and early ZS, Adreno LRZ). The cutout variant is only
	 * used where a fully transparent texel would otherwise change something:
	 *  - opaque cutouts (threshold 0.5): the discard is the alpha test itself;
	 *  - alpha-to-coverage into the multisampled framebuffer: alpha 0 has no coverage, neither
	 *    color nor depth is written - no discard;
	 *  - blended cutouts (threshold 0): needed when depth is written, or when the blend adds
	 *    the color whatever its alpha; SrcAlpha with One or InvSrcAlpha and no depth write leave
	 *    the framebuffer as it was for alpha 0 - no discard.
	 *  - other blended cutouts that write no depth: when the blend has a source color that leaves
	 *    the framebuffer as it is - 0 if the destination factor is One, InvSrcAlpha or InvSrcColor
	 *    (the source term is 0, the destination's 1), 1 for the multiplying Zero with SrcColor or
	 *    SrcAlpha and DstColor with Zero - the shader puts that color out where it would have
	 *    discarded (ARX_CUTOUT_SELECT, at its very end: fog and gamma keep alpha): every channel of
	 *    every sample comes out as the discard left it, and the program has no discard.
	 * alpha-to-coverage needs a multisampled target: the MSAA framebuffer, or the window.
	 */
	bool cutoutDiscard = m_state.getAlphaCutout();
	bool cutoutSelect = false;
	if(cutoutDiscard && alphaToCoverage && (m_glesMSAAFramebuffer || m_glesWindowSamples > 1)) {
		cutoutDiscard = false;
	} else if(cutoutDiscard && m_glesAlphaThreshold == 0.f && !m_state.getDepthWrite()
	          && srcFactor == BlendSrcAlpha && (dstFactor == BlendOne || dstFactor == BlendInvSrcAlpha)) {
		cutoutDiscard = false;
	} else if(cutoutDiscard && !m_state.getDepthWrite()) {
		if(dstFactor == BlendOne || dstFactor == BlendInvSrcAlpha || dstFactor == BlendInvSrcColor) {
			cutoutDiscard = false;
			cutoutSelect = true;
			m_glesCutoutNeutral = 0.f;
		} else if((srcFactor == BlendZero && (dstFactor == BlendSrcColor || dstFactor == BlendSrcAlpha))
		          || (srcFactor == BlendDstColor && dstFactor == BlendZero)) {
			cutoutDiscard = false;
			cutoutSelect = true;
			m_glesCutoutNeutral = 1.f;
		}
	}
	m_glesAlphaCutout = cutoutDiscard;
	m_glesCutoutSelect = cutoutSelect;
	// GL_TEXTURE0 is always the active unit outside of GLTextureStage::apply().
	for(size_t i = 0; i < m_TextureStages.size() && i <= maxTextureStage; ++i) {
		GetTextureStage(i)->apply();
	}
#else

	
	if(m_glstate != m_state) {
		
		if(m_glstate.getCull() != m_state.getCull()) {
			if(m_state.getCull()) {
				glEnable(GL_CULL_FACE);
			} else {
				glDisable(GL_CULL_FACE);
			}
		}
		
		if(m_glstate.getFog() != m_state.getFog()) {
			if(m_state.getFog()) {
				glEnable(GL_FOG);
			} else {
				glDisable(GL_FOG);
			}
		}
		
		if(m_glstate.getBlendSrc() != m_state.getBlendSrc()
		   || m_glstate.getBlendDst() != m_state.getBlendDst()
		   || m_glstate.getAlphaCutout() != m_state.getAlphaCutout()) {
			
			enum TestMode {
				TestSS,
				TestA2C,
				TestStrict,
				TestConservative,
				TestNone,
			};
			
			bool useSS = m_hasMSAA && hasSampleShading() && config.video.alphaCutoutAntialiasing == int(CrispAlphaCutoutAA);
			bool useA2C = m_hasMSAA && config.video.alphaCutoutAntialiasing == int(FuzzyAlphaCutoutAA);
			
			/* When rendering alpha cutouts with alpha blending enabled we still
			* need to 'discard' transparent texels, as blending might not use the src alpha!
			* On the other hand, we can't use GL_SAMPLE_ALPHA_TO_COVERAGE when blending
			* as that could result in the src alpha being applied twice (e.g. for text).
			* So we must toggle between alpha to coverage and alpha test when toggling blending.
			*/
			BlendingFactor blendSrc = m_state.getBlendSrc();
			BlendingFactor blendDst = m_state.getBlendDst();
			TestMode alphaTest = TestNone;
			if(m_state.getAlphaCutout()) {
				arx_assert_msg(blendSrc != BlendInvSrcAlpha && blendDst != BlendSrcAlpha,
				               "inverted alpha blending combined with alpha test makes no sense");
				if(blendSrc == BlendOne && blendDst == BlendZero) {
					alphaTest = useSS ? TestSS : useA2C ? TestA2C : TestStrict;
				} else if(blendSrc == BlendOne && blendDst == BlendOne) {
					blendSrc = BlendSrcAlpha;
					alphaTest = TestConservative; // optimization only, could use TestNone
				} else if(blendSrc == BlendSrcAlpha || blendDst == BlendInvSrcAlpha) {
					alphaTest = TestConservative;
				} else {
					alphaTest = useSS ? TestSS : TestStrict;
				}
			}
			
			if(m_glsampleShading && alphaTest != TestSS) {
				glDisable(GL_SAMPLE_SHADING_ARB);
				m_glsampleShading = false;
			} else if(!m_glsampleShading && alphaTest == TestSS) {
				glEnable(GL_SAMPLE_SHADING_ARB);
				m_glsampleShading = true;
			}
			
			if(m_glalphaToCoverage && alphaTest != TestA2C) {
				glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
				m_glalphaToCoverage = false;
			} else if(!m_glalphaToCoverage && alphaTest == TestA2C) {
				glEnable(GL_SAMPLE_ALPHA_TO_COVERAGE);
				m_glalphaToCoverage = true;
			}
			
			if(alphaTest == TestNone) {
				if(m_glalphaFunc >= 0.f) {
					glAlphaFunc(GL_ALWAYS, 0.f);
					m_glalphaFunc = -1.f;
				}
			} else if(alphaTest == TestConservative || alphaTest == TestA2C) {
				if(m_glalphaFunc != 0.f) {
					glAlphaFunc(GL_GREATER, 0.f);
					m_glalphaFunc = 0.f;
				}
			} else {
				if(m_glalphaFunc != 0.5f) {
					glAlphaFunc(GL_GREATER, 0.5f);
					m_glalphaFunc = 0.5f;
				}
			}
			
			GLenum glblendSrc = arxToGlBlendFactor[blendSrc];
			GLenum glblendDst = arxToGlBlendFactor[blendDst];
			if(m_glblendSrc != glblendSrc || m_glblendDst != glblendDst) {
				glBlendFunc(glblendSrc, glblendDst);
				m_glblendSrc = glblendSrc;
				m_glblendDst = glblendDst;
			}
			
		}
		
		if(m_glstate.getDepthTest() != m_state.getDepthTest()) {
			glDepthFunc(m_state.getDepthTest() ? GL_LEQUAL : GL_ALWAYS);
		}
		
		if(m_glstate.getDepthWrite() != m_state.getDepthWrite()) {
			glDepthMask(m_state.getDepthWrite() ? GL_TRUE : GL_FALSE);
		}
		
		if(m_glstate.getDepthOffset() != m_state.getDepthOffset()) {
			GLfloat depthOffset = -GLfloat(m_state.getDepthOffset());
			glPolygonOffset(depthOffset, depthOffset);
		}
		
		m_glstate = m_state;
	}
	
	for(size_t i = 0; i <= maxTextureStage; i++) {
		GetTextureStage(i)->apply();
	}
	

#endif
}

#ifdef ANDROID
namespace {

//! MSAA sample count, resolved in tile memory by GL_EXT_multisampled_render_to_texture
const GLsizei glesMSAASamples = 2;

//! Texture unit for copying the resolved MSAA image, above the renderer's texture stages
const GLuint glesCopyTextureUnit = 3;

//! Number of texture stages compiled into each stage bucket of the shader variants
const int glesStageCounts[5] = { 0, 1, 3, 1, 1 };
//! The one-stage buckets with their combiner compiled in (ARX_COMBINE0_*)
const size_t glesBucketModulateSelect = 3; //!< color op modulate, alpha op select the texture's
const size_t glesBucketModulate = 4;       //!< color and alpha op modulate

/*
 * Linked programs are not evicted: a built variant stays until the renderer shuts down.
 *
 * There are only GLESProgramVariantCount of them, an ordinary scene uses 15-20, and all of them
 * resident take a few MB with a native driver and some 10-20 MB under ANGLE - next to the level's
 * textures, even on ARMv7. What an eviction saved was paid back with a hitch every time the
 * variant came back: a program binary load, and under ANGLE new Vulkan shader modules and
 * pipelines for it. With the ARMv7 limits (16 programs, 2 MB estimated, which ANGLE's large
 * binaries filled with a handful) variants were rebuilt every few seconds: the freezes.
 * The estimate below (GL_PROGRAM_BINARY_LENGTH, or this fixed value) is for the statistics only.
 */
const size_t glesProgramDefaultEstimate = 64 * 1024;

GLuint compileGLESShader(GLenum type, const std::string & source) {
	GLuint shader = glCreateShader(type);
	if(!shader) {
		LogError << "Could not create GLES shader";
		return 0;
	}
	const char * text = source.c_str();
	glShaderSource(shader, 1, &text, nullptr);
	glCompileShader(shader);
	GLint compiled = GL_FALSE;
	glGetShaderiv(shader, GL_COMPILE_STATUS, &compiled);
	if(compiled != GL_TRUE) {
		GLint length = 0;
		glGetShaderiv(shader, GL_INFO_LOG_LENGTH, &length);
		std::string log(size_t(std::max(1, length)), '\0');
		glGetShaderInfoLog(shader, GLsizei(log.size()), nullptr, log.data());
		LogError << "GLES shader compilation failed: " << log;
		glDeleteShader(shader);
		return 0;
	}
	return shader;
}

//! Directory of the program binary cache, set from Java through JNA (empty: no cache).
//! Written on the java side's thread, read on the render thread: guarded, read through glesProgramCacheDir()
std::mutex g_glesProgramCacheDirMutex;
std::string g_glesProgramCacheDir;

std::string glesProgramCacheDir() {
	std::lock_guard<std::mutex> lock(g_glesProgramCacheDirMutex);
	return g_glesProgramCacheDir;
}

/*
 * Program binary cache (OpenGL ES 3.2 feature level)
 *
 * One file per program, named after a hash of the shader sources and the driver
 * identification (vendor, renderer, version strings). The driver can still reject a
 * binary, for example after an update that kept the version strings: the program is
 * then compiled from source again and the file replaced.
 */
const char glesProgramCacheMagic[4] = { 'A', 'R', 'X', 'P' };
const u32 glesProgramCacheVersion = 1;
const u32 glesProgramCacheMaxSize = 64 * 1024 * 1024;

struct GLESProgramCacheHeader {
	char magic[4];
	u32 version;
	u64 key;
	u32 format;
	u32 size;
};

struct GLESProgramCache {
	std::string directory;
	u64 driverHash = 0;
	const std::vector<GLint> * formats = nullptr;
	std::vector<std::string> usedFiles;
	size_t loaded = 0;
	size_t compiled = 0;
	size_t failed = 0; //!< binaries that existed but could not be used
};

u64 hashBytes(u64 hash, const void * data, size_t size) {
	const unsigned char * bytes = static_cast<const unsigned char *>(data);
	for(size_t i = 0; i < size; i++) {
		hash ^= bytes[i];
		hash *= 1099511628211ull;
	}
	return hash;
}

u64 hashString(u64 hash, const char * string) {
	if(string) {
		hash = hashBytes(hash, string, std::strlen(string));
	}
	return hashBytes(hash, "", 1);
}

std::string glesProgramCacheFile(u64 key) {
	char name[32];
	std::snprintf(name, sizeof(name), "%016llx.bin", static_cast<unsigned long long>(key));
	return name;
}

GLuint loadCachedGLESProgram(GLESProgramCache & cache, const std::string & file, u64 key) {

	const std::string path = cache.directory + "/" + file;
	FILE * stream = std::fopen(path.c_str(), "rb");
	if(!stream) {
		return 0;
	}

	cache.failed++; // undone below when the binary is usable
	GLESProgramCacheHeader header;
	std::vector<char> binary;
	// Only formats the driver lists may be passed to glProgramBinary(): anything else is
	// an error, and errors are undefined behavior in a no-error context.
	bool valid = std::fread(&header, sizeof(header), 1, stream) == 1
	             && std::memcmp(header.magic, glesProgramCacheMagic, sizeof(header.magic)) == 0
	             && header.version == glesProgramCacheVersion && header.key == key
	             && header.size > 0 && header.size <= glesProgramCacheMaxSize
	             && std::find(cache.formats->begin(), cache.formats->end(), GLint(header.format))
	                != cache.formats->end();
	if(valid) {
		binary.resize(header.size);
		valid = std::fread(binary.data(), 1, binary.size(), stream) == binary.size();
	}
	std::fclose(stream);
	if(!valid) {
		std::remove(path.c_str());
		return 0;
	}

	GLuint program = glCreateProgram();
	if(!program) {
		return 0;
	}
	glProgramBinary(program, GLenum(header.format), binary.data(), GLsizei(binary.size()));
	GLint linked = GL_FALSE;
	glGetProgramiv(program, GL_LINK_STATUS, &linked);
	if(linked != GL_TRUE) {
		glDeleteProgram(program);
		std::remove(path.c_str());
		return 0;
	}

	cache.failed--;
	return program;
}

void saveCachedGLESProgram(const GLESProgramCache & cache, GLuint program, const std::string & file,
                           u64 key) {

	GLint length = 0;
	glGetProgramiv(program, GL_PROGRAM_BINARY_LENGTH, &length);
	if(length <= 0 || u32(length) > glesProgramCacheMaxSize) {
		return;
	}

	std::vector<char> binary(static_cast<size_t>(length));
	GLsizei written = 0;
	GLenum format = GL_NONE;
	glGetProgramBinary(program, length, &written, &format, binary.data());
	if(written <= 0) {
		return;
	}

	GLESProgramCacheHeader header;
	std::memcpy(header.magic, glesProgramCacheMagic, sizeof(header.magic));
	header.version = glesProgramCacheVersion;
	header.key = key;
	header.format = u32(format);
	header.size = u32(written);

	// Write to a temporary file first so an interrupted write never leaves a broken binary.
	const std::string path = cache.directory + "/" + file;
	const std::string temporary = path + ".tmp";
	FILE * stream = std::fopen(temporary.c_str(), "wb");
	if(!stream) {
		return;
	}
	bool ok = std::fwrite(&header, sizeof(header), 1, stream) == 1
	                  && std::fwrite(binary.data(), 1, size_t(written), stream) == size_t(written);
	ok = (std::fclose(stream) == 0) && ok;
	if(!ok || std::rename(temporary.c_str(), path.c_str()) != 0) {
		std::remove(temporary.c_str());
	}

}

//! Remove binaries of other shader sources or driver versions
void cleanGLESProgramCache(const GLESProgramCache & cache) {

	DIR * directory = opendir(cache.directory.c_str());
	if(!directory) {
		return;
	}

	while(dirent * entry = readdir(directory)) {
		const std::string name = entry->d_name;
		const bool binary = name.size() == 20 && name.compare(16, 4, ".bin") == 0;
		const bool temporary = name.size() == 24 && name.compare(16, 8, ".bin.tmp") == 0;
		if((!binary && !temporary) || name.find_first_not_of("0123456789abcdef") != 16) {
			continue;
		}
		if(temporary || std::find(cache.usedFiles.begin(), cache.usedFiles.end(), name) == cache.usedFiles.end()) {
			std::remove((cache.directory + "/" + name).c_str());
		}
	}

	closedir(directory);
}

u64 glesProgramCacheKey(u64 driverHash, const std::string & vertexSource, const std::string & fragmentSource) {
	u64 key = hashBytes(driverHash, vertexSource.data(), vertexSource.size());
	key = hashBytes(key, "", 1);
	return hashBytes(key, fragmentSource.data(), fragmentSource.size());
}

GLuint buildGLESProgram(const std::string & vertexSource, const std::string & fragmentSource,
                        GLESProgramCache * cache) {

	u64 key = 0;
	std::string file;
	if(cache) {
		key = glesProgramCacheKey(cache->driverHash, vertexSource, fragmentSource);
		file = glesProgramCacheFile(key);
		cache->usedFiles.push_back(file);
		if(GLuint program = loadCachedGLESProgram(*cache, file, key)) {
			cache->loaded++;
			return program;
		}
	}

	GLuint vertex = compileGLESShader(GL_VERTEX_SHADER, vertexSource);
	if(!vertex) {
		return 0;
	}
	GLuint fragment = compileGLESShader(GL_FRAGMENT_SHADER, fragmentSource);
	if(!fragment) {
		glDeleteShader(vertex);
		return 0;
	}

	GLuint program = glCreateProgram();
	if(!program) {
		LogError << "Could not create GLES shader program";
		glDeleteShader(vertex);
		glDeleteShader(fragment);
		return 0;
	}
	glAttachShader(program, vertex);
	glAttachShader(program, fragment);
	glBindAttribLocation(program, GLESAttributePosition, "aPosition");
	glBindAttribLocation(program, GLESAttributeColor, "aColor");
	glBindAttribLocation(program, GLESAttributeTexCoord0, "aTexCoord0");
	glBindAttribLocation(program, GLESAttributeTexCoord1, "aTexCoord1");
	glBindAttribLocation(program, GLESAttributeTexCoord2, "aTexCoord2");
	glBindAttribLocation(program, GLESAttributeNormal, "aNormal");
	glBindAttribLocation(program, GLESAttributeWorldPosition, "aWorldPosition");
	glBindAttribLocation(program, GLESAttributeLightSet, "aLightSet");
	glBindAttribLocation(program, GLESAttributeTile, "aTile");
	if(cache) {
		glProgramParameteri(program, GL_PROGRAM_BINARY_RETRIEVABLE_HINT, GL_TRUE);
	}
	glLinkProgram(program);
	glDeleteShader(vertex);
	glDeleteShader(fragment);

	GLint linked = GL_FALSE;
	glGetProgramiv(program, GL_LINK_STATUS, &linked);
	if(linked != GL_TRUE) {
		GLint length = 0;
		glGetProgramiv(program, GL_INFO_LOG_LENGTH, &length);
		std::string log(size_t(std::max(1, length)), '\0');
		glGetProgramInfoLog(program, GLsizei(log.size()), nullptr, log.data());
		LogError << "GLES program link failed: " << log;
		glDeleteProgram(program);
		return 0;
	}

	if(cache) {
		saveCachedGLESProgram(*cache, program, file, key);
		cache->compiled++;
	}

	return program;
}

/*
 * Shader sources are assembled as <prefix><variant defines><body>, GLSL ES 3.20.
 * "#version" has to stay on the very first line.
 */
const char * const glesShaderPrefix =
	"#version 320 es\n"
	"#define ARX_VS_IN in\n"
	"#define ARX_VARYING_OUT out\n"
	"#define ARX_VARYING_IN in\n"
	"#define ARX_TEXTURE texture\n"
	"#define ARX_FRAG_COLOR arxFragColor\n";

/*
 * Variants: ARX_STAGES (0, 1 or 3 texture stages), ARX_ALPHA_CUTOUT (discard) or ARX_CUTOUT_SELECT
 * (the same test, the blend's neutral color put out instead), ARX_FOG, ARX_GAMMA and ARX_LIGHTING.
 * Nothing in the shaders branches on uniforms, values that only depend on uniforms
 * (MVP matrix, fog plane and scale, texture combiner coefficients) come from the CPU.
 * Linear fog is evaluated per vertex: the fog factor is affine in the vertex position,
 * so interpolating it is exact and only the clamp is left to the fragment shader.
 *
 * ARX_LIGHTING computes the vertex color the way ApplyLight() and ApplyTileLights() do
 * on the CPU (see GPULightSet and docs/gles3-gpu-lighting.md). The loop runs over the
 * lights of one set, which the CPU already culled for the room or model.
 */
const char * const glesVertexShader = R"(
precision highp float;
ARX_VS_IN highp vec4 aPosition;
ARX_VS_IN mediump vec4 aColor;
uniform highp mat4 uMVP;
ARX_VARYING_OUT mediump vec4 vColor;
#if ARX_STAGES >= 1
ARX_VS_IN highp vec2 aTexCoord0;
ARX_VARYING_OUT highp vec2 vTexCoord0;
#endif
#if ARX_STAGES >= 3
ARX_VS_IN highp vec2 aTexCoord1;
ARX_VS_IN highp vec2 aTexCoord2;
ARX_VARYING_OUT highp vec2 vTexCoord1;
ARX_VARYING_OUT highp vec2 vTexCoord2;
#endif
#ifdef ARX_FOG
uniform highp vec4 uFogPlane;
uniform highp vec2 uFogParams;
ARX_VARYING_OUT mediump float vFog;
#endif
#ifdef ARX_LIGHTING
ARX_VS_IN highp vec3 aNormal;
ARX_VS_IN highp vec3 aWorldPosition;
ARX_VS_IN highp uint aLightSet;
ARX_VS_IN highp vec2 aTile;
struct ArxLight {
    highp vec4 position; // xyz: position, w: fall start
    highp vec4 color;    // rgb: color (0-255), w: fall end
    highp vec4 falloff;  // x: 1 / (fall end - fall start), y: intensity * GLOBAL_LIGHT_FACTOR
};
struct ArxLightSet {
    highp vec4 ambient;    // rgb: ambient (0-255), w: weight of the vertex color
    highp vec4 factor;     // rgb: color factor, w: diffuse factor
    highp vec4 term;       // rgb: added color (0-255), w: number of lights
    highp vec4 options;    // x: 1 for the background's tile light lists
    highp uvec4 lights[2]; // indices into uLights, 8 bits each
};
layout(std140) uniform ArxLights {
    ArxLight uLights[ARX_MAX_LIGHTS];
};
layout(std140) uniform ArxLightSets {
    ArxLightSet uLightSets[ARX_MAX_LIGHT_SETS];
};
// The distance of the CPU lighting: fdist() is ffsqrt(), a bit approximation of the square root that
// overestimates by up to 6 %. The game was always lit with it (ApplyLight(), ApplyTileLights(), the
// desktop renderer): with an exact distance the lights reached farther and every lit surface came out
// brighter. The same unsigned arithmetic, wrapping below 1.0 as the CPU's does.
highp float arxFfsqrt(highp float f) {
    return uintBitsToFloat(((floatBitsToUint(f) - 0x3f800000u) >> 1u) + 0x3f800000u);
}
mediump vec4 arxLighting() {
    // Every index and the loop are bounded by constants: whatever a vertex reads (a light set
    // past the ones uploaded for this scene holds whatever the fresh buffer memory held), the
    // shader stays a short one. An unbounded count made a vertex job run for a second, until
    // the GPU stopped it - and the GPU did nothing else meanwhile, the system's UI neither.
    int set = int(min(aLightSet, uint(ARX_MAX_LIGHT_SETS - 1)));
    highp vec4 ambient = uLightSets[set].ambient;
    highp vec4 factor = uLightSets[set].factor;
    highp vec4 term = uLightSets[set].term;
    // The static lighting of the background is stored as bytes, restore the exact values
    highp vec3 vertexColor = aColor.rgb;
    highp vec3 color = ambient.rgb + floor(vertexColor * 255.0 + 0.5) * ambient.w;
    int count = clamp(int(term.w), 0, ARX_MAX_LIGHT_SET_SIZE);
    for(int i = 0; i < ARX_MAX_LIGHT_SET_SIZE; i++) {
        if(i >= count) {
            break;
        }
        highp uint word = uLightSets[set].lights[i >> 4][(i >> 2) & 3];
        int light = min(int((word >> uint((i & 3) * 8)) & 255u), ARX_MAX_LIGHTS - 1);
        highp vec4 position = uLights[light].position;
        if(uLightSets[set].options.x > 0.5) {
            // The background: only the lights of the polygon's tile list, ComputeTileLights()'s
            // closerThan(tile center, light xz, fallend + 60)
            highp vec2 fromTile = aTile - position.xz;
            highp float listRadius = uLights[light].color.w + 60.0;
            if(!(dot(fromTile, fromTile) < listRadius * listRadius)) {
                continue;
            }
        }
        highp vec3 toLight = position.xyz - aWorldPosition;
        highp float distance2 = dot(toLight, toLight);
        // ApplyLight(): glm::normalize() (1 / sqrt), the cosine scaled step by step, then the color
        highp float cosangle = dot(aNormal, toLight * (1.0 / sqrt(max(distance2, 1e-20))));
        if(cosangle > 0.0) {
            highp vec4 lightColor = uLights[light].color;
            highp vec4 falloff = uLights[light].falloff;
            highp float lightDistance = arxFfsqrt(distance2);
            if(lightDistance <= position.w) {
                cosangle *= falloff.y;
            } else {
                highp float p = (lightColor.w - lightDistance) * falloff.x;
                cosangle = (p <= 0.0) ? 0.0 : cosangle * (p * falloff.y);
            }
            cosangle *= factor.w;
            color += lightColor.rgb * cosangle;
        }
    }
    // Like the integer conversion and clipByte255() on the CPU
    color = floor(clamp(color * factor.rgb + term.rgb, 0.0, 255.0));
    return vec4(color * (1.0 / 255.0), 1.0);
}
#endif
void main() {
    gl_Position = uMVP * aPosition;
#ifdef ARX_LIGHTING
    vColor = arxLighting();
#else
    vColor = aColor;
#endif
#if ARX_STAGES >= 1
    vTexCoord0 = aTexCoord0;
#endif
#if ARX_STAGES >= 3
    vTexCoord1 = aTexCoord1;
    vTexCoord2 = aTexCoord2;
#endif
#ifdef ARX_FOG
    vFog = (uFogParams.x - dot(uFogPlane, aPosition)) * uFogParams.y;
#endif
}
)";

/*
 * Texture stages implement the fixed-function combiner as
 *   result = clamp(previous * A + texel * B + previous * texel * C, 0, 1)
 * with per-stage coefficients (rgb for the color operation, a for the alpha operation).
 * Color math runs in mediump (FP16 on Mali), texture coordinates stay highp.
 */
const char * const glesFragmentShader = R"(
precision mediump float;
#ifdef GL_FRAGMENT_PRECISION_HIGH
#define ARX_HIGHP highp
#else
#define ARX_HIGHP mediump
#endif
out vec4 arxFragColor;
ARX_VARYING_IN mediump vec4 vColor;
#ifdef ARX_GAMMA
uniform float uInvGamma;
uniform float uGammaInverted;
#endif
#if ARX_STAGES >= 1
uniform sampler2D uTexture0;
#if !defined(ARX_COMBINE0_MODULATE_SELECT) && !defined(ARX_COMBINE0_MODULATE)
uniform vec4 uStageA0;
uniform vec4 uStageB0;
uniform vec4 uStageC0;
#endif
uniform float uLodBias0;
ARX_VARYING_IN ARX_HIGHP vec2 vTexCoord0;
#endif
#if ARX_STAGES >= 3
uniform sampler2D uTexture1;
uniform sampler2D uTexture2;
uniform vec4 uStageA1;
uniform vec4 uStageB1;
uniform vec4 uStageC1;
uniform vec4 uStageA2;
uniform vec4 uStageB2;
uniform vec4 uStageC2;
uniform float uLodBias1;
uniform float uLodBias2;
ARX_VARYING_IN ARX_HIGHP vec2 vTexCoord1;
ARX_VARYING_IN ARX_HIGHP vec2 vTexCoord2;
#endif
#if defined(ARX_ALPHA_CUTOUT) || defined(ARX_CUTOUT_SELECT)
uniform float uAlphaThreshold;
#endif
#ifdef ARX_CUTOUT_SELECT
uniform float uCutoutNeutral;
#endif
#ifdef ARX_FOG
uniform vec3 uFogColor;
ARX_VARYING_IN mediump float vFog;
#endif
void main() {
    vec4 color = vColor;
#if ARX_STAGES >= 1
    vec4 texel0 = ARX_TEXTURE(uTexture0, vTexCoord0, uLodBias0);
#if defined(ARX_COMBINE0_MODULATE_SELECT)
    // The combiner below with A = 0, B = (0, 0, 0, 1), C = (1, 1, 1, 0): the products by 0 and the sums with 0
    // are exact, so is this
    color = clamp(vec4(color.rgb * texel0.rgb, texel0.a), 0.0, 1.0);
#elif defined(ARX_COMBINE0_MODULATE)
    // A = B = 0, C = 1
    color = clamp(color * texel0, 0.0, 1.0);
#else
    color = clamp(color * uStageA0 + texel0 * uStageB0 + color * texel0 * uStageC0, 0.0, 1.0);
#endif
#endif
#if ARX_STAGES >= 3
    vec4 texel1 = ARX_TEXTURE(uTexture1, vTexCoord1, uLodBias1);
    color = clamp(color * uStageA1 + texel1 * uStageB1 + color * texel1 * uStageC1, 0.0, 1.0);
    vec4 texel2 = ARX_TEXTURE(uTexture2, vTexCoord2, uLodBias2);
    color = clamp(color * uStageA2 + texel2 * uStageB2 + color * texel2 * uStageC2, 0.0, 1.0);
#endif
#ifdef ARX_ALPHA_CUTOUT
    if(color.a <= uAlphaThreshold) discard;
#endif
#ifdef ARX_FOG
    color.rgb = mix(uFogColor, color.rgb, clamp(vFog, 0.0, 1.0));
#endif
#ifdef ARX_GAMMA
    // Brightness: gamma curve like the desktop window gamma ramp, blacks and whites stay.
    // With uGammaInverted the color is what this draw takes away from the framebuffer
    // (dst * (1 - color): shadows, scorch marks, fades), so the curve goes on what is
    // kept, like the ramp would after the blend.
    vec3 gammaIn = mix(color.rgb, vec3(1.0) - color.rgb, uGammaInverted);
    vec3 gammaOut = pow(gammaIn, vec3(uInvGamma));
    color.rgb = mix(gammaOut, vec3(1.0) - gammaOut, uGammaInverted);
#endif
#ifdef ARX_CUTOUT_SELECT
    // The alpha cutout without discard: the color this draw's blend leaves the framebuffer with
    color = (color.a <= uAlphaThreshold) ? vec4(uCutoutNeutral) : color;
#endif
    ARX_FRAG_COLOR = color;
}
)";

//! Full-screen copy of the resolved MSAA texture into the window surface
const char * const glesCopyVertexShader = R"(
precision highp float;
ARX_VS_IN highp vec2 aPosition;
ARX_VARYING_OUT highp vec2 vTexCoord;
void main() {
    vTexCoord = aPosition * 0.5 + 0.5;
    gl_Position = vec4(aPosition, 0.0, 1.0);
}
)";

const char * const glesCopyFragmentShader = R"(
precision mediump float;
#ifdef GL_FRAGMENT_PRECISION_HIGH
#define ARX_HIGHP highp
#else
#define ARX_HIGHP mediump
#endif
out vec4 arxFragColor;
uniform sampler2D uTexture;
ARX_VARYING_IN ARX_HIGHP vec2 vTexCoord;
void main() {
    ARX_FRAG_COLOR = ARX_TEXTURE(uTexture, vTexCoord);
}
)";

//! Combiner coefficients (see glesFragmentShader) for one texture operation
void glesCombinerCoefficients(TextureStage::TextureOp op, float & a, float & b, float & c) {
	a = 0.f;
	b = 0.f;
	c = 0.f;
	switch(op) {
		case TextureStage::OpDisable:    a = 1.f; break;
		case TextureStage::OpSelectArg1: b = 1.f; break;
		case TextureStage::OpModulate:   c = 1.f; break;
		case TextureStage::OpModulate2X: c = 2.f; break;
		case TextureStage::OpModulate4X: c = 4.f; break;
	}
}

} // namespace

extern "C" {

//! Directory for cached OpenGL ES program binaries, empty or null disables the cache
__attribute__((used)) __attribute__((visibility("default")))
void setGLESShaderCacheDir(const char * path) {
	std::lock_guard<std::mutex> lock(g_glesProgramCacheDirMutex);
	g_glesProgramCacheDir = (path != nullptr) ? path : "";
}

}

bool OpenGLRenderer::initializeGLESProgram() {

	shutdownGLESProgram();

	// Programs are built once and stay resident (acquireGLESProgram(), see glesProgramDefaultEstimate).
	// The variants of an ordinary scene are built here, never while rendering; the others on their
	// first use. Linked programs are cached on disk when a cache directory is set, so building one
	// is a binary load rather than a compile.
	m_glesProgramStats = GLESProgramCacheStats();
	m_glesProgramCacheEnabled = false;
	GLESProgramCache cacheStorage;
	GLESProgramCache * cache = nullptr;
	const std::string programCacheDir = glesProgramCacheDir();
	if(!m_glesProgramBinaryFormats.empty() && !programCacheDir.empty()) {
		mkdir(programCacheDir.c_str(), 0700);
		cacheStorage.directory = programCacheDir;
		cacheStorage.formats = &m_glesProgramBinaryFormats;
		u64 driverHash = hashString(14695981039346656037ull, "arx-gles-program-cache");
		const GLenum strings[] = { GL_VENDOR, GL_RENDERER, GL_VERSION, GL_SHADING_LANGUAGE_VERSION };
		for(GLenum name : strings) {
			driverHash = hashString(driverHash, reinterpret_cast<const char *>(glGetString(name)));
		}
		cacheStorage.driverHash = driverHash;
		cache = &cacheStorage;
		m_glesProgramCacheEnabled = true;
		m_glesProgramCacheDirectory = cacheStorage.directory;
		m_glesProgramCacheDriverHash = driverHash;
	}

	const std::string prefix = glesShaderPrefix;

	// Lighting variants are an optimization: if they fail, the CPU lights everything
	bool lighting = m_glesLightingSupported;
	m_glesLightBufferSize = 0;
	m_glesLightSetBufferSize = 0;

	for(size_t variant = 0; variant < GLESProgramVariantCount; variant++) {
		const bool lit = (variant & GLESProgramLighting) != 0;
		m_glesProgramAvailable[variant] = !lit || lighting;
		m_glesProgramFailed[variant] = false;
	}

	// Prewarm: the variants of an ordinary scene, most frequent first, within the count
	// limit. The gamma bit follows the current brightness setting.
	const size_t gammaBit = (std::abs(m_glesGamma - 1.f) > 0.001f) ? size_t(GLESProgramGamma) : 0;
	std::vector<size_t> prewarm;
	const size_t buckets[5] = { glesBucketModulateSelect, glesBucketModulate, 1, 2, 0 };
	for(size_t fog = 0; fog < 2; fog++) {
		for(size_t bucket : buckets) {
			for(size_t cutout = 0; cutout < 2; cutout++) {
				size_t variant = (bucket << GLESProgramStageBucketShift) | gammaBit;
				variant |= (fog == 0) ? size_t(GLESProgramFog) : 0; // fogged world geometry first
				variant |= cutout ? size_t(GLESProgramAlphaCutout) : 0;
				prewarm.push_back(variant);
				if(lighting && bucket != 0) {
					prewarm.push_back(variant | GLESProgramLighting);
				}
			}
		}
	}

	size_t built = 0;
	for(size_t variant : prewarm) {
		const bool lit = (variant & GLESProgramLighting) != 0;
		if(!m_glesProgramAvailable[variant]) {
			continue;
		}
		if(buildGLESProgramVariant(variant)) {
			built++;
			continue;
		}
		if(lit) {
			// A lit program that does not build or lacks its uniform blocks: CPU lighting
			LogWarning << "GLES lighting programs are not available, lighting on the CPU";
			lighting = false;
			m_glesLighting = false;
			for(size_t other = 0; other < GLESProgramVariantCount; other++) {
				if(other & GLESProgramLighting) {
					if(m_glesPrograms[other].id) {
						evictGLESProgram(other);
					}
					m_glesProgramAvailable[other] = false;
				}
			}
			continue;
		}
		shutdownGLESProgram();
		return false;
	}

	// Binary files of every variant this context can build stay in the disk cache, prewarmed or not
	if(cache) {
		for(size_t variant = 0; variant < GLESProgramVariantCount; variant++) {
			if(m_glesProgramAvailable[variant]) {
				const std::string defines = glesProgramDefines(variant);
				const u64 key = glesProgramCacheKey(cache->driverHash, defines + glesVertexShader,
				                                    defines + glesFragmentShader);
				cache->usedFiles.push_back(glesProgramCacheFile(key));
			}
		}
	}

	// Copy of the resolved MSAA image into the window surface. Only the
	// GL_EXT_multisampled_render_to_texture path can need it (the fallback of its blit), the
	// multisampled framebuffer path resolves into the window with glBlitFramebuffer() itself.
	if(m_glesMaxMSAASamples > 1 && !m_glesMSAAResolveBlit) {
		m_glesCopyProgram = buildGLESProgram(prefix + glesCopyVertexShader, prefix + glesCopyFragmentShader,
		                                     cache);
		if(m_glesCopyProgram) {
			glUseProgram(m_glesCopyProgram);
			m_glesBoundProgram = m_glesCopyProgram;
			GLint sampler = glGetUniformLocation(m_glesCopyProgram, "uTexture");
			if(sampler >= 0) {
				glUniform1i(sampler, GLint(glesCopyTextureUnit));
			}
			// One triangle covering the whole viewport
			const GLfloat triangle[] = { -1.f, -1.f, 3.f, -1.f, -1.f, 3.f };
			glGenBuffers(1, &m_glesCopyVertices);
			bindBuffer(m_glesCopyVertices);
			glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(sizeof(triangle)), triangle, GL_STATIC_DRAW);
			bindBuffer(GL_NONE);
		} else {
			LogWarning << "MSAA is not available: could not build the GLES copy program";
		}
	}

	glUseProgram(0);
	m_glesBoundProgram = 0;

	if(lighting && !createGLESLightingBuffers()) {
		LogWarning << "Could not create the GLES lighting buffers, lighting on the CPU";
		lighting = false;
	}
	if(!lighting) {
		m_glesLighting = false;
		for(size_t variant = 0; variant < GLESProgramVariantCount; variant++) {
			if(variant & GLESProgramLighting) {
				if(m_glesPrograms[variant].id) {
					evictGLESProgram(variant);
				}
				m_glesProgramAvailable[variant] = false;
			}
		}
		shutdownGLESLighting();
	} else {
		m_glesLighting = true;
		LogInfo << "GLES dynamic lighting: vertex shader, " << m_glesMaxLights << " lights and "
		        << m_glesMaxLightSets << " light sets per scene, up to " << glesMaxLightSetSize
		        << " lights per set";
	}

	if(cache) {
		cleanGLESProgramCache(*cache);
		LogInfo << "GLES program cache: " << m_glesProgramStats.diskLoads << " loaded, "
		        << m_glesProgramStats.compiles << " compiled (" << cache->directory << ")";
	} else if(!programCacheDir.empty()) {
		LogInfo << "GLES program cache disabled: the driver has no program binary formats";
	}
	LogInfo << "GLES programs: " << built << " prewarmed (" << (m_glesProgramBytes / 1024)
	        << " KiB estimated), built programs stay resident";

	return true;
}

std::string OpenGLRenderer::glesProgramDefines(size_t variant) const {

	std::string defines = glesShaderPrefix;
	defines += "#define ARX_STAGES ";
	defines += std::to_string(glesStageCounts[variant >> GLESProgramStageBucketShift]);
	defines += "\n";
	if((variant >> GLESProgramStageBucketShift) == glesBucketModulateSelect) {
		defines += "#define ARX_COMBINE0_MODULATE_SELECT 1\n";
	} else if((variant >> GLESProgramStageBucketShift) == glesBucketModulate) {
		defines += "#define ARX_COMBINE0_MODULATE 1\n";
	}
	if(variant & GLESProgramAlphaCutout) {
		defines += "#define ARX_ALPHA_CUTOUT 1\n";
	}
	if(variant & GLESProgramCutoutSelect) {
		defines += "#define ARX_CUTOUT_SELECT 1\n";
	}
	if(variant & GLESProgramFog) {
		defines += "#define ARX_FOG 1\n";
	}
	if(variant & GLESProgramGamma) {
		defines += "#define ARX_GAMMA 1\n";
	}
	if(variant & GLESProgramLighting) {
		defines += "#define ARX_LIGHTING 1\n";
		defines += "#define ARX_MAX_LIGHTS " + std::to_string(m_glesMaxLights) + "\n";
		defines += "#define ARX_MAX_LIGHT_SETS " + std::to_string(m_glesMaxLightSets) + "\n";
		defines += "#define ARX_MAX_LIGHT_SET_SIZE " + std::to_string(glesMaxLightSetSize) + "\n";
	}
	return defines;
}

/*!
 * Builds the program of a variant into its slot and makes it the most recently used one:
 * from the disk binary cache when possible, else from source. Uniform locations, sampler
 * units and uniform block bindings are set up again, the uniform value cache starts empty,
 * so a rebuilt program behaves exactly like one that was never evicted.
 */
bool OpenGLRenderer::buildGLESProgramVariant(size_t variant) {

	arx_assert(variant < GLESProgramVariantCount && !m_glesPrograms[variant].id);

	GLESProgramCache cacheStorage;
	GLESProgramCache * cache = nullptr;
	if(m_glesProgramCacheEnabled) {
		cacheStorage.directory = m_glesProgramCacheDirectory;
		cacheStorage.driverHash = m_glesProgramCacheDriverHash;
		cacheStorage.formats = &m_glesProgramBinaryFormats;
		cache = &cacheStorage;
	}

	const std::string defines = glesProgramDefines(variant);
	GLuint id = buildGLESProgram(defines + glesVertexShader, defines + glesFragmentShader, cache);
	if(cache) {
		m_glesProgramStats.diskLoads += cache->loaded;
		m_glesProgramStats.diskFailures += cache->failed;
		m_glesProgramStats.compiles += cache->compiled;
	} else if(id) {
		m_glesProgramStats.compiles++;
	}
	if(id && (variant & GLESProgramLighting)) {
		// (the blocks' sizes grow the reservations of the next scenes, see uploadGLESLighting())
		if(!setupGLESLightingProgram(id)) {
			glDeleteProgram(id);
			id = 0;
		}
	}
	if(!id) {
		m_glesProgramStats.buildFailures++;
		return false;
	}

	GLESProgram & program = m_glesPrograms[variant];
	program = GLESProgram();
	program.id = id;
	program.uniformMVP = glGetUniformLocation(id, "uMVP");
	program.uniformFogPlane = glGetUniformLocation(id, "uFogPlane");
	program.uniformFogParams = glGetUniformLocation(id, "uFogParams");
	program.uniformFogColor = glGetUniformLocation(id, "uFogColor");
	program.uniformAlphaThreshold = glGetUniformLocation(id, "uAlphaThreshold");
	program.uniformCutoutNeutral = glGetUniformLocation(id, "uCutoutNeutral");
	program.uniformInvGamma = glGetUniformLocation(id, "uInvGamma");
	program.uniformGammaInverted = glGetUniformLocation(id, "uGammaInverted");

	const char * samplerNames[3] = { "uTexture0", "uTexture1", "uTexture2" };
	const char * stageANames[3] = { "uStageA0", "uStageA1", "uStageA2" };
	const char * stageBNames[3] = { "uStageB0", "uStageB1", "uStageB2" };
	const char * stageCNames[3] = { "uStageC0", "uStageC1", "uStageC2" };
	const char * lodBiasNames[3] = { "uLodBias0", "uLodBias1", "uLodBias2" };
	glUseProgram(id);
	m_glesBoundProgram = id;
	for(GLint i = 0; i < 3; ++i) {
		GLint sampler = glGetUniformLocation(id, samplerNames[i]);
		if(sampler >= 0) {
			glUniform1i(sampler, i);
		}
		program.uniformStageA[i] = glGetUniformLocation(id, stageANames[i]);
		program.uniformStageB[i] = glGetUniformLocation(id, stageBNames[i]);
		program.uniformStageC[i] = glGetUniformLocation(id, stageCNames[i]);
		program.uniformLodBias[i] = glGetUniformLocation(id, lodBiasNames[i]);
	}

	// Size estimate for the statistics (see glesProgramDefaultEstimate)
	GLint length = 0;
	if(!m_glesProgramBinaryFormats.empty()) {
		glGetProgramiv(id, GL_PROGRAM_BINARY_LENGTH, &length);
	}
	program.estimatedBytes = (length > 0) ? size_t(length) : glesProgramDefaultEstimate;

	// Most recently used
	program.lastUsedFrame = m_glesFrame;
	program.lruPrev = -1;
	program.lruNext = m_glesProgramMRU;
	if(m_glesProgramMRU >= 0) {
		m_glesPrograms[m_glesProgramMRU].lruPrev = int(variant);
	}
	m_glesProgramMRU = int(variant);
	if(m_glesProgramLRU < 0) {
		m_glesProgramLRU = int(variant);
	}
	m_glesProgramCount++;
	m_glesProgramBytes += program.estimatedBytes;
	m_glesProgramStats.peakCount = std::max(m_glesProgramStats.peakCount, m_glesProgramCount);
	m_glesProgramStats.peakBytes = std::max(m_glesProgramStats.peakBytes, m_glesProgramBytes);

	return true;
}

void OpenGLRenderer::unlinkGLESProgram(size_t variant) {

	GLESProgram & program = m_glesPrograms[variant];
	if(program.lruPrev >= 0) {
		m_glesPrograms[program.lruPrev].lruNext = program.lruNext;
	} else {
		m_glesProgramMRU = program.lruNext;
	}
	if(program.lruNext >= 0) {
		m_glesPrograms[program.lruNext].lruPrev = program.lruPrev;
	} else {
		m_glesProgramLRU = program.lruPrev;
	}
	program.lruPrev = program.lruNext = -1;
}

void OpenGLRenderer::touchGLESProgram(size_t variant) {

	GLESProgram & program = m_glesPrograms[variant];
	program.lastUsedFrame = m_glesFrame;
	if(m_glesProgramMRU == int(variant)) {
		return;
	}
	unlinkGLESProgram(variant);
	program.lruNext = m_glesProgramMRU;
	if(m_glesProgramMRU >= 0) {
		m_glesPrograms[m_glesProgramMRU].lruPrev = int(variant);
	}
	m_glesProgramMRU = int(variant);
	if(m_glesProgramLRU < 0) {
		m_glesProgramLRU = int(variant);
	}
}

/*!
 * Deletes the GL program of a resident variant. A program that is the current one is
 * unbound first, so m_glesBoundProgram never names a deleted object: a later program the
 * driver gives the same name to is bound with glUseProgram() like any other.
 */
void OpenGLRenderer::evictGLESProgram(size_t variant) {

	GLESProgram & program = m_glesPrograms[variant];
	if(!program.id) {
		return;
	}
	unlinkGLESProgram(variant);
	if(m_glesBoundProgram == program.id) {
		glUseProgram(0);
		m_glesBoundProgram = 0;
	}
	glDeleteProgram(program.id);
	m_glesProgramCount--;
	m_glesProgramBytes -= program.estimatedBytes;
	program = GLESProgram(); // uniform locations and cached values go with the object
}

/*!
 * The program of a variant, built if it is not resident (disk binary cache, else source).
 * A lookup is an index into m_glesPrograms; a hit moves the slot to the front of the LRU list.
 */
OpenGLRenderer::GLESProgram * OpenGLRenderer::acquireGLESProgram(size_t variant) {

	GLESProgram & program = m_glesPrograms[variant];
	if(program.id) {
		m_glesProgramStats.hits++;
		touchGLESProgram(variant);
		return &program;
	}

	if(!m_glesProgramAvailable[variant] || m_glesProgramFailed[variant]) {
		return nullptr;
	}

	m_glesProgramStats.misses++;
	if(!buildGLESProgramVariant(variant)) {
		m_glesProgramFailed[variant] = true;
		LogError << "Could not build GLES program variant " << variant;
		return nullptr;
	}
	LogDebug("GLES program variant " << variant << " built while rendering");

	return &program;
}

void OpenGLRenderer::logGLESProgramCacheStats(const char * when) const {
	const GLESProgramCacheStats & s = m_glesProgramStats;
	LogInfo << "GLES program cache (" << when << "): " << s.hits << " hits, " << s.misses << " misses, "
	        << s.evictions << " evictions, " << s.diskLoads << " disk loads, " << s.diskFailures
	        << " unusable binaries, " << s.compiles << " compiles, " << s.buildFailures << " failures, "
	        << m_glesProgramCount << " resident (peak " << s.peakCount << "), "
	        << (m_glesProgramBytes / 1024) << " KiB estimated (peak " << (s.peakBytes / 1024) << " KiB), "
	        << s.overLimit << " trims over limit";
}

void OpenGLRenderer::shutdownGLESProgram() {

	shutdownGLESLighting();

	if(m_glesBoundProgram) {
		glUseProgram(0);
		m_glesBoundProgram = 0;
	}

	if(m_glesProgramStats.hits || m_glesProgramStats.misses) {
		logGLESProgramCacheStats("shutdown");
	}

	// Context destroyed or renderer shut down: every program object of this context goes,
	// nothing of the LRU state survives into the next context.
	for(size_t variant = 0; variant < GLESProgramVariantCount; variant++) {
		GLESProgram & program = m_glesPrograms[variant];
		if(program.id) {
			glDeleteProgram(program.id);
		}
		program = GLESProgram();
		m_glesProgramAvailable[variant] = false;
		m_glesProgramFailed[variant] = false;
	}
	m_glesProgramMRU = m_glesProgramLRU = -1;
	m_glesProgramCount = 0;
	m_glesProgramBytes = 0;

	if(m_glesCopyProgram) {
		glDeleteProgram(m_glesCopyProgram);
		m_glesCopyProgram = 0;
	}

	if(m_glesCopyVertices) {
		unbindBuffer(m_glesCopyVertices);
		glDeleteBuffers(1, &m_glesCopyVertices);
		m_glesCopyVertices = 0;
	}

}

void OpenGLRenderer::prepareGLESProgram(bool transformed, bool lit) {

	// Texture stages that contribute to this draw
	GLTextureStage * stages[3] = { nullptr, nullptr, nullptr };
	bool active[3] = { false, false, false };
	size_t usedStages = 0;
	for(size_t i = 0; i < 3 && i < m_TextureStages.size() && i <= maxTextureStage; ++i) {
		stages[i] = GetTextureStage(i);
		active[i] = stages[i]->getTexture() && stages[i]->isEnabled();
		if(active[i]) {
			usedStages = i + 1;
		}
	}

	size_t bucket = (usedStages == 0) ? 0 : (usedStages == 1) ? 1 : 2;
	if(bucket == 1) {
		// Nearly every draw: the combiner compiled in, no coefficients (see glesFragmentShader)
		const TextureStage::TextureOp colorOp = stages[0]->getColorOp();
		const TextureStage::TextureOp alphaOp = stages[0]->getAlphaOp();
		if(colorOp == TextureStage::OpModulate && alphaOp == TextureStage::OpSelectArg1) {
			bucket = glesBucketModulateSelect;
		} else if(colorOp == TextureStage::OpModulate && alphaOp == TextureStage::OpModulate) {
			bucket = glesBucketModulate;
		}
	}
	size_t variant = bucket << GLESProgramStageBucketShift;
	if(m_glesAlphaCutout) {
		variant |= GLESProgramAlphaCutout;
	} else if(m_glesCutoutSelect) {
		variant |= GLESProgramCutoutSelect;
	}
	if(m_state.getFog()) {
		variant |= GLESProgramFog;
	}
	if(std::abs(m_glesGamma - 1.f) > 0.001f) {
		variant |= GLESProgramGamma;
	}
	if(lit) {
		arx_assert(m_glesLighting);
		variant |= GLESProgramLighting;
	}

	GLESProgram * resident = acquireGLESProgram(variant);
	if(!resident) {
		return;
	}
	GLESProgram & program = *resident;

	if(m_glesBoundProgram != program.id) {
		glUseProgram(program.id);
		m_glesBoundProgram = program.id;
	}

	if(lit) {
		uploadGLESLighting();
		if(!m_glesLitDraw && m_glesLightSetAttribute != m_glesRoomLightSet) {
			// Room geometry uses one light set for the whole draw: a constant attribute value
			// (the SMY_VERTEX layout keeps the array disabled)
			glVertexAttribI4ui(GLESAttributeLightSet, m_glesRoomLightSet, 0, 0, 0);
			m_glesLightSetAttribute = m_glesRoomLightSet;
		}
	}

	const bool cacheValid = program.cacheValid;

	// Both transforms only change with the view, projection or viewport size
	const glm::mat4 * mvp;
	glm::vec4 fogPlane;
	if(transformed) {
		if(!m_glesWorldTransformValid) {
			m_glesWorldTransform = m_projection * m_view;
			// Fog distance: the view-space depth. Arx uses a left-handed view where visible
			// points have z > 0 (createProjectionMatrix() in Camera.cpp puts +z into clip w),
			// the same distance the fixed-function fog of the desktop renderer uses. Taking
			// -z made every distance negative, so the fog factor was always clamped to 1.
			m_glesWorldFogPlane = glm::vec4(m_view[0][2], m_view[1][2], m_view[2][2], m_view[3][2]);
			m_glesWorldTransformValid = true;
		}
		mvp = &m_glesWorldTransform;
		fogPlane = m_glesWorldFogPlane;
	} else {
		// Pre-transformed vertices: pixel coordinates, the view depth is in w
		const Vec2i size(std::max(1, viewport.width()), std::max(1, viewport.height()));
		if(size != m_glesScreenTransformSize) {
			glm::mat4 screen(1.f);
			screen = glm::translate(screen, glm::vec3(-1.f, 1.f, 0.f));
			screen = glm::scale(screen, glm::vec3(2.f / float(size.x), -2.f / float(size.y), 1.f));
			screen = glm::translate(screen, glm::vec3(0.5f, 0.5f, 0.f));
			m_glesScreenTransform = screen;
			m_glesScreenTransformSize = size;
		}
		mvp = &m_glesScreenTransform;
		fogPlane = glm::vec4(0.f, 0.f, 0.f, 1.f);
	}

	if(program.uniformMVP >= 0
	   && (!cacheValid || std::memcmp(glm::value_ptr(program.mvp), glm::value_ptr(*mvp), sizeof(glm::mat4)) != 0)) {
		glUniformMatrix4fv(program.uniformMVP, 1, GL_FALSE, glm::value_ptr(*mvp));
		program.mvp = *mvp;
	}

	if(program.uniformFogPlane >= 0 && (!cacheValid || program.fogPlane != fogPlane)) {
		glUniform4f(program.uniformFogPlane, fogPlane.x, fogPlane.y, fogPlane.z, fogPlane.w);
		program.fogPlane = fogPlane;
	}

	if(program.uniformFogParams >= 0) {
		const float fogEnd = m_glesFogEnd;
		const float fogScale = 1.f / (m_glesFogEnd - m_glesFogStart);
		if(!cacheValid || program.fogParams[0] != fogEnd || program.fogParams[1] != fogScale) {
			glUniform2f(program.uniformFogParams, fogEnd, fogScale);
			program.fogParams[0] = fogEnd;
			program.fogParams[1] = fogScale;
		}
	}

	if(program.uniformFogColor >= 0) {
		Color4f fog(m_glesFogColor);
		if(!cacheValid || program.fogColor[0] != fog.r || program.fogColor[1] != fog.g
		   || program.fogColor[2] != fog.b) {
			glUniform3f(program.uniformFogColor, fog.r, fog.g, fog.b);
			program.fogColor[0] = fog.r;
			program.fogColor[1] = fog.g;
			program.fogColor[2] = fog.b;
		}
	}

	if(program.uniformAlphaThreshold >= 0
	   && (!cacheValid || program.alphaThreshold != m_glesAlphaThreshold)) {
		glUniform1f(program.uniformAlphaThreshold, m_glesAlphaThreshold);
		program.alphaThreshold = m_glesAlphaThreshold;
	}

	if(program.uniformCutoutNeutral >= 0
	   && (!cacheValid || program.cutoutNeutral != m_glesCutoutNeutral)) {
		glUniform1f(program.uniformCutoutNeutral, m_glesCutoutNeutral);
		program.cutoutNeutral = m_glesCutoutNeutral;
	}

	if(program.uniformInvGamma >= 0) {
		const float invGamma = 1.f / m_glesGamma;
		if(!cacheValid || program.invGamma != invGamma) {
			glUniform1f(program.uniformInvGamma, invGamma);
			program.invGamma = invGamma;
		}
	}

	if(program.uniformGammaInverted >= 0) {
		// ZERO, ONE_MINUS_SRC_COLOR: the fragment color only darkens what is behind it.
		// Applying the curve to it directly turned faint texels into visible steps, the
		// blob shadows showed every quad as a dark square.
		const float inverted = (m_state.getBlendSrc() == BlendZero
		                        && m_state.getBlendDst() == BlendInvSrcColor) ? 1.f : 0.f;
		if(!cacheValid || program.gammaInverted != inverted) {
			glUniform1f(program.uniformGammaInverted, inverted);
			program.gammaInverted = inverted;
		}
	}

	const size_t stageCount = size_t(glesStageCounts[bucket]);
	for(size_t i = 0; i < stageCount; ++i) {

		float a[4] = { 1.f, 1.f, 1.f, 1.f };
		float b[4] = { 0.f, 0.f, 0.f, 0.f };
		float c[4] = { 0.f, 0.f, 0.f, 0.f };
		if(active[i]) {
			glesCombinerCoefficients(stages[i]->getColorOp(), a[0], b[0], c[0]);
			a[1] = a[2] = a[0];
			b[1] = b[2] = b[0];
			c[1] = c[2] = c[0];
			glesCombinerCoefficients(stages[i]->getAlphaOp(), a[3], b[3], c[3]);
		}

		if(program.uniformStageA[i] >= 0 && (!cacheValid || std::memcmp(program.stageA[i], a, sizeof(a)) != 0)) {
			glUniform4fv(program.uniformStageA[i], 1, a);
			std::memcpy(program.stageA[i], a, sizeof(a));
		}
		if(program.uniformStageB[i] >= 0 && (!cacheValid || std::memcmp(program.stageB[i], b, sizeof(b)) != 0)) {
			glUniform4fv(program.uniformStageB[i], 1, b);
			std::memcpy(program.stageB[i], b, sizeof(b));
		}
		if(program.uniformStageC[i] >= 0 && (!cacheValid || std::memcmp(program.stageC[i], c, sizeof(c)) != 0)) {
			glUniform4fv(program.uniformStageC[i], 1, c);
			std::memcpy(program.stageC[i], c, sizeof(c));
		}

		const float lodBias = stages[i] ? stages[i]->getMipMapLODBias() : 0.f;
		if(program.uniformLodBias[i] >= 0 && (!cacheValid || program.lodBias[i] != lodBias)) {
			glUniform1f(program.uniformLodBias[i], lodBias);
			program.lodBias[i] = lodBias;
		}

	}

	program.cacheValid = true;
}

bool OpenGLRenderer::setupGLESLightingProgram(GLuint program) {

	const GLuint lights = glGetUniformBlockIndex(program, "ArxLights");
	const GLuint sets = glGetUniformBlockIndex(program, "ArxLightSets");
	if(lights == GL_INVALID_INDEX || sets == GL_INVALID_INDEX) {
		LogError << "GLES lighting program without its uniform blocks";
		return false;
	}

	glUniformBlockBinding(program, lights, glesLightBinding);
	glUniformBlockBinding(program, sets, glesLightSetBinding);

	// The bound buffers must cover the whole blocks: the std140 sizes, unless the driver says more
	GLint lightsSize = 0;
	GLint setsSize = 0;
	glGetActiveUniformBlockiv(program, lights, GL_UNIFORM_BLOCK_DATA_SIZE, &lightsSize);
	glGetActiveUniformBlockiv(program, sets, GL_UNIFORM_BLOCK_DATA_SIZE, &setsSize);
	m_glesLightBufferSize = std::max(m_glesLightBufferSize, size_t(std::max(lightsSize, GLint(0))));
	m_glesLightSetBufferSize = std::max(m_glesLightSetBufferSize, size_t(std::max(setsSize, GLint(0))));

	return true;
}

bool OpenGLRenderer::createGLESLightingBuffers() {

	static_assert(sizeof(GLESLight) == 3 * 16, "ArxLight std140 layout");
	static_assert(sizeof(GLESLightSet) == 6 * 16, "ArxLightSet std140 layout");
	static_assert(sizeof(TexturedVertexLighting) == 28, "unexpected TexturedVertexLighting padding");

	m_glesLightBufferSize = std::max(m_glesLightBufferSize, m_glesMaxLights * sizeof(GLESLight));
	m_glesLightSetBufferSize = std::max(m_glesLightSetBufferSize, m_glesMaxLightSets * sizeof(GLESLightSet));

	// The blocks are reservations in the uniform stream, the lit vertices go into the vertex stream
	m_glesLights.reserve(m_glesMaxLights);
	m_glesLightSets.reserve(m_glesMaxLightSets);
	m_glesUploadedLights = 0;
	m_glesUploadedLightSets = 0;
	m_glesLightData = nullptr;
	m_glesLightSetData = nullptr;

	return true;
}

void OpenGLRenderer::shutdownGLESLighting() {

	m_glesLighting = false;

	if(m_glesLightData) {
		glBindBufferBase(GL_UNIFORM_BUFFER, glesLightBinding, GL_NONE);
		glBindBufferBase(GL_UNIFORM_BUFFER, glesLightSetBinding, GL_NONE);
	}
	m_glesLightData = nullptr;
	m_glesLightSetData = nullptr;

	m_glesLights.clear();
	m_glesLightSets.clear();
	m_glesLightKeys.clear();
	m_glesUploadedLights = 0;
	m_glesUploadedLightSets = 0;
	m_glesRoomLightSet = InvalidGPULightSet;
	m_glesLightSetAttribute = InvalidGPULightSet;
	m_glesLitDraw = false;

}

bool OpenGLRenderer::createGLESStreams() {

	// Every stream starts small and moves to bigger slots when a frame needs more (see GLESStreamBuffer)
	GLint uniformAlignment = 0;
	glGetIntegerv(GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT, &uniformAlignment);
	const size_t uniformBlockAlignment = size_t(std::max(uniformAlignment, GLint(16)));

	return m_glesVertexStream.create("vertex", 2 * 1024 * 1024, 16, m_hasBufferStorage)
	       && m_glesIndexStream.create("index", 512 * 1024, 4, m_hasBufferStorage)
	       && m_glesUniformStream.create("uniform", 512 * 1024, uniformBlockAlignment, m_hasBufferStorage);
}

void OpenGLRenderer::destroyGLESStreams() {
	m_glesVertexStream.destroy();
	m_glesIndexStream.destroy();
	m_glesUniformStream.destroy();
	m_glesFrameFences.destroy();
	m_glesLightData = nullptr;
	m_glesLightSetData = nullptr;
}

size_t OpenGLRenderer::getMaxGPULightSetSize() const {
	return m_glesLighting ? glesMaxLightSetSize : 0;
}

void OpenGLRenderer::resetGPULightSets() {

	m_glesLights.clear();
	m_glesLightSets.clear();
	m_glesLightKeys.clear();

	// Queued draws may still read the old entries: the next upload reserves new blocks
	m_glesLightData = nullptr;
	m_glesLightSetData = nullptr;
	m_glesUploadedLights = 0;
	m_glesUploadedLightSets = 0;

	m_glesRoomLightSet = InvalidGPULightSet;

}

u32 OpenGLRenderer::addGPULightSet(const GPULightSet & set, const GPULight * lights, size_t count) {

	if(!m_glesLighting || count > glesMaxLightSetSize || m_glesLightSets.size() >= m_glesMaxLightSets) {
		return InvalidGPULightSet;
	}

	// Lights already stored for an earlier set of this scene are shared
	GLESLight converted[glesMaxLightSetSize];
	u32 indices[glesMaxLightSetSize];
	size_t added = 0;
	for(size_t i = 0; i < count; i++) {

		const GPULight & light = lights[i];
		GLESLight & data = converted[i];
		data.position[0] = light.pos.x;
		data.position[1] = light.pos.y;
		data.position[2] = light.pos.z;
		data.position[3] = light.fallStart;
		data.color[0] = light.color.r;
		data.color[1] = light.color.g;
		data.color[2] = light.color.b;
		data.color[3] = light.fallEnd;
		data.falloff[0] = light.fallDiffMul;
		data.falloff[1] = light.intensity;
		data.falloff[2] = 0.f;
		data.falloff[3] = 0.f;

		indices[i] = InvalidGPULightSet;
		if(light.key) {
			auto it = m_glesLightKeys.find(light.key);
			if(it != m_glesLightKeys.end()
			   && std::memcmp(&m_glesLights[it->second], &data, sizeof(GLESLight)) == 0) {
				indices[i] = it->second;
			}
		}
		if(indices[i] == InvalidGPULightSet) {
			added++;
		}

	}

	if(m_glesLights.size() + added > m_glesMaxLights) {
		return InvalidGPULightSet;
	}

	GLESLightSet data;
	std::memset(&data, 0, sizeof(data));
	data.ambient[0] = set.ambient.r;
	data.ambient[1] = set.ambient.g;
	data.ambient[2] = set.ambient.b;
	data.ambient[3] = set.vertexColorWeight;
	data.factor[0] = set.factor.r;
	data.factor[1] = set.factor.g;
	data.factor[2] = set.factor.b;
	data.factor[3] = set.diffuse;
	data.term[0] = set.term.r;
	data.term[1] = set.term.g;
	data.term[2] = set.term.b;
	data.term[3] = float(count);
	data.options[0] = set.tileLights ? 1.f : 0.f;

	for(size_t i = 0; i < count; i++) {
		u32 index = indices[i];
		if(index == InvalidGPULightSet) {
			index = u32(m_glesLights.size());
			m_glesLights.push_back(converted[i]);
			if(lights[i].key) {
				m_glesLightKeys[lights[i].key] = index;
			}
		}
		arx_assert(index < 256);
		data.lights[i / 4] |= index << (8 * (i % 4));
	}

	m_glesLightSets.push_back(data);

	return u32(m_glesLightSets.size() - 1);
}

void OpenGLRenderer::setGPULightSet(u32 set) {
	arx_assert(set == InvalidGPULightSet || set < m_glesLightSets.size());
	m_glesRoomLightSet = m_glesLighting ? set : InvalidGPULightSet;
}

void OpenGLRenderer::uploadGLESLighting() {

	if(m_glesUploadedLights == m_glesLights.size() && m_glesUploadedLightSets == m_glesLightSets.size()) {
		return;
	}

	if(!m_glesLightData) {
		// The scene's blocks, whole (the light sets index into them): a reservation in the frame's slot of the
		// uniform stream, appended to until the next resetGPULightSets() or frame
		const GLESStreamBuffer::Allocation lights = m_glesUniformStream.allocate(m_glesLightBufferSize, 0, false);
		const GLESStreamBuffer::Allocation sets = m_glesUniformStream.allocate(m_glesLightSetBufferSize, 0, false);
		if(!lights.data || !sets.data) {
			return;
		}
		glBindBufferRange(GL_UNIFORM_BUFFER, glesLightBinding, lights.buffer, GLintptr(lights.offset),
		                  GLsizeiptr(m_glesLightBufferSize));
		glBindBufferRange(GL_UNIFORM_BUFFER, glesLightSetBinding, sets.buffer, GLintptr(sets.offset),
		                  GLsizeiptr(m_glesLightSetBufferSize));
		m_glesLightData = static_cast<char *>(lights.data);
		m_glesLightSetData = static_cast<char *>(sets.data);
		m_glesLightBuffer = lights.buffer;
		m_glesLightOffset = lights.offset;
		m_glesLightSetBuffer = sets.buffer;
		m_glesLightSetOffset = sets.offset;
		m_glesUploadedLights = 0;
		m_glesUploadedLightSets = 0;
	}

	// Only the entries added since the last upload: draws already issued read the ones before
	if(m_glesUploadedLights < m_glesLights.size()) {
		const size_t offset = m_glesUploadedLights * sizeof(GLESLight);
		const size_t bytes = (m_glesLights.size() - m_glesUploadedLights) * sizeof(GLESLight);
		std::memcpy(m_glesLightData + offset, &m_glesLights[m_glesUploadedLights], bytes);
		m_glesUniformStream.markWritten(m_glesLightBuffer, m_glesLightOffset + offset, bytes);
		m_glesUploadedLights = m_glesLights.size();
	}
	if(m_glesUploadedLightSets < m_glesLightSets.size()) {
		const size_t offset = m_glesUploadedLightSets * sizeof(GLESLightSet);
		const size_t bytes = (m_glesLightSets.size() - m_glesUploadedLightSets) * sizeof(GLESLightSet);
		std::memcpy(m_glesLightSetData + offset, &m_glesLightSets[m_glesUploadedLightSets], bytes);
		m_glesUniformStream.markWritten(m_glesLightSetBuffer, m_glesLightSetOffset + offset, bytes);
		m_glesUploadedLightSets = m_glesLightSets.size();
	}

}

void OpenGLRenderer::drawLitTriangles(const TexturedVertex * vertices, const TexturedVertexLighting * lighting,
                                      size_t count) {

	arx_assert(count % 3 == 0);

	if(!m_glesLighting) {
		return;
	}

	const u32 lightingAttributes = glesAttributeBit(GLESAttributeNormal)
	                               | glesAttributeBit(GLESAttributeWorldPosition)
	                               | glesAttributeBit(GLESAttributeLightSet);

	while(count >= 3) {

		size_t batch = std::min(count, glesLitVertexCapacity);
		batch -= batch % 3;

		// Both arrays in the frame's vertex stream, each at a multiple of its vertex size: one first vertex
		// selects both
		const size_t lightingStride = sizeof(TexturedVertexLighting);
		const GLESStreamBuffer::Allocation vertexData = m_glesVertexStream.allocate(batch * sizeof(TexturedVertex),
		                                                                            sizeof(TexturedVertex));
		const GLESStreamBuffer::Allocation lightingData = m_glesVertexStream.allocate(batch * lightingStride,
		                                                                              lightingStride);
		if(!vertexData.data || !lightingData.data) {
			break;
		}
		std::memcpy(vertexData.data, vertices, batch * sizeof(TexturedVertex));
		std::memcpy(lightingData.data, lighting, batch * lightingStride);
		const size_t vertexFirst = vertexData.offset / sizeof(TexturedVertex);
		const size_t lightingFirst = lightingData.offset / lightingStride;

		m_glesLitDraw = true;
		beforeDraw<TexturedVertex>();
		m_glesLitDraw = false;

		// The arrays start where the vertices of this draw do: first 0 for both
		const size_t vertexOffset = vertexFirst * sizeof(TexturedVertex);
		const size_t lightingOffset = lightingFirst * lightingStride;
		if(bindGLESLitVertexLayout(vertexData.buffer, vertexOffset, lightingData.buffer, lightingOffset)) {
			// The layout's vertex array object holds the formats, both buffers are bound
		} else {
			switchVertexArray(GL_TexturedVertexLit, nullptr, 1, nullptr, lightingAttributes);
			bindBuffer(vertexData.buffer);
			glVertexAttribPointer(GLESAttributePosition, 4, GL_FLOAT, GL_FALSE, sizeof(TexturedVertex),
			                      vertexAttributeOffset(nullptr, vertexOffset + offsetof(TexturedVertex, p)));
			glVertexAttribPointer(GLESAttributeColor, 4, GL_UNSIGNED_BYTE, GL_TRUE, sizeof(TexturedVertex),
			                      vertexAttributeOffset(nullptr, vertexOffset + offsetof(TexturedVertex, color)));
			setVertexArrayTexCoord(0, vertexAttributeOffset(nullptr, vertexOffset + offsetof(TexturedVertex, uv)),
			                       sizeof(TexturedVertex));
			bindBuffer(lightingData.buffer);
			glVertexAttribPointer(GLESAttributeNormal, 3, GL_FLOAT, GL_FALSE, GLsizei(lightingStride),
			                      vertexAttributeOffset(nullptr, lightingOffset + offsetof(TexturedVertexLighting, normal)));
			glVertexAttribPointer(GLESAttributeWorldPosition, 3, GL_FLOAT, GL_FALSE, GLsizei(lightingStride),
			                      vertexAttributeOffset(nullptr, lightingOffset + offsetof(TexturedVertexLighting, position)));
			glVertexAttribIPointer(GLESAttributeLightSet, 1, GL_UNSIGNED_INT, GLsizei(lightingStride),
			                       vertexAttributeOffset(nullptr, lightingOffset + offsetof(TexturedVertexLighting, lightSet)));
			clearVertexArray(nullptr);
		}

		flushGLESStreams();
		glDrawArrays(GL_TRIANGLES, 0, GLsizei(batch));

		vertices += batch;
		lighting += batch;
		count -= batch;

	}

	// The current value of an attribute is undefined after a draw with its array enabled
	m_glesLightSetAttribute = InvalidGPULightSet;

}

/*
 * Render passes on tile-based GPUs
 *
 * A frame renders into a single framebuffer: the MSAA framebuffer when antialiasing is
 * enabled, the window surface otherwise.
 *  - Every attachment is cleared before the first draw (Clear() calls of the game,
 *    completed by startRenderPass()), so nothing is ever loaded into tile memory.
 *  - Depth is invalidated before the pass ends, so it never leaves tile memory.
 *  - Multisampled color is resolved into a single-sampled texture as part of the tile
 *    write-back (GL_EXT_multisampled_render_to_texture), the extra samples never reach
 *    memory. The window surface cannot be that texture, so the image needs one more
 *    pass into the window: a glBlitFramebuffer() from a single-sampled framebuffer
 *    around the texture (no shader, no draw state), a full-screen copy draw where the
 *    window cannot take the blit (RGB565, a multisampled window).
 *  - Without that extension the multisampled framebuffer is resolved into the window
 *    with glBlitFramebuffer() while its render pass is still open (one pass under ANGLE
 *    as long as it does not pre-rotate the window).
 * That framebuffer is for a window without samples (MSAA turned on in the menu after the start, a driver without
 * such a window): a multisampled window (ArxGame::initWindow) is drawn into directly and resolved by the same pass.
 */

void OpenGLRenderer::beginFrame() {

	m_glesPassStarted = false;
	m_glesPassCleared = 0;

	// The swap is just behind and no render pass is open: the one place of a frame where a fence does not cut a
	// pass. The fence of the frame presented, and the one question about the frames before it (no flush, no wait).
	m_glesFrameFences.presented(m_glesFrame);

	// A snapshot of an earlier frame, if the GPU is done with it
	completeSnapshot(false);

	// The streams' slots of this frame, written four frames ago (a new buffer if the GPU is not done with that
	// frame); the light blocks and the index ranges of the last frame are not written into again
	m_glesVertexStream.beginFrame(m_glesFrame, m_glesFrameFences);
	m_glesIndexStream.beginFrame(m_glesFrame, m_glesFrameFences);
	m_glesUniformStream.beginFrame(m_glesFrame, m_glesFrameFences);
	m_glesLightData = nullptr;
	m_glesLightSetData = nullptr;
	m_glesUploadedLights = 0;
	m_glesUploadedLightSets = 0;
	m_glesIndexRanges.clear();

	// Binds the framebuffer for this frame. Its previous contents stay valid until the
	// first draw or clear, for snapshots taken between frames.
	updateMultisampleFramebuffer();

}

void OpenGLRenderer::endFrame() {

	m_glesFrame++;

	if(m_glesMSAAFramebuffer) {
		resolveMultisampleFramebuffer();
	} else {
		invalidateAttachments(true, false, true);
	}

	// The frame's last writes; its fence comes after the swap (beginFrame())
	m_glesVertexStream.endFrame();
	m_glesIndexStream.endFrame();
	m_glesUniformStream.endFrame();

#ifdef ANDROID
	trimTextureUploadMemoryIfIdle();
#endif

}

void OpenGLRenderer::startRenderPass() {

	BufferFlags missing = 0;
	if(!(m_glesPassCleared & GL_COLOR_BUFFER_BIT)) {
		missing |= ColorBuffer;
	}
	if(!(m_glesPassCleared & GL_DEPTH_BUFFER_BIT)) {
		missing |= DepthBuffer;
	}
	if(missing) {
		Clear(missing, Color::black, 1.f);
	}

	m_glesPassStarted = true;

}

void OpenGLRenderer::invalidateAttachments(bool defaultFramebuffer, bool color, bool depth) {

	if(!m_hasInvalidateFramebuffer) {
		return;
	}

	GLenum attachments[3];
	GLsizei count = 0;
	if(color) {
		attachments[count++] = defaultFramebuffer ? GLenum(GL_COLOR) : GLenum(GL_COLOR_ATTACHMENT0);
	}
	if(depth) {
		if(defaultFramebuffer) {
			attachments[count++] = GL_DEPTH;
			attachments[count++] = GL_STENCIL;
		} else {
			attachments[count++] = GL_DEPTH_ATTACHMENT;
		}
	}
	if(count == 0) {
		return;
	}

	glInvalidateFramebuffer(GL_FRAMEBUFFER, count, attachments);

}

bool OpenGLRenderer::updateMultisampleFramebuffer() {

	const Vec2i size = mainApp->getWindow()->getSize();
	const bool canResolve = m_glesMSAAResolveBlit || (m_glesCopyProgram && m_glesCopyVertices);
	const bool wanted = config.video.antialiasing && m_glesMaxMSAASamples > 1 && canResolve
	                    && !m_glesMSAAFailed && size.x > 0 && size.y > 0;
	if(!wanted || m_glesWindowSamples > 1) {
		destroyMultisampleFramebuffer();
		// A multisampled window: its samples are the MSAA (alpha to coverage and sample shading work on it)
		m_MSAALevel = m_glesWindowSamples;
		return false;
	}

	if(m_glesMSAAFramebuffer && size == m_glesMSAASize) {
		glBindFramebuffer(GL_FRAMEBUFFER, m_glesMSAAFramebuffer);
		return true;
	}

	destroyMultisampleFramebuffer();

	const GLsizei samples = std::min(GLsizei(m_glesMaxMSAASamples), glesMSAASamples);

	if(m_glesMSAAResolveBlit) {

		// Multisampled color and depth, resolved into the window by resolveMultisampleFramebuffer().
		// Drivers round the sample count up to one they support (Mali has no 2x MSAA).
		glGenRenderbuffers(1, &m_glesMSAAColorBuffer);
		glBindRenderbuffer(GL_RENDERBUFFER, m_glesMSAAColorBuffer);
		glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, m_glesWindowColorFormat, size.x, size.y);
		GLint actualSamples = 0;
		glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_SAMPLES, &actualSamples);
		glGenRenderbuffers(1, &m_glesMSAADepth);
		glBindRenderbuffer(GL_RENDERBUFFER, m_glesMSAADepth);
		glRenderbufferStorageMultisample(GL_RENDERBUFFER, samples, m_glesDepthFormat, size.x, size.y);
		glBindRenderbuffer(GL_RENDERBUFFER, GL_NONE);

		glGenFramebuffers(1, &m_glesMSAAFramebuffer);
		glBindFramebuffer(GL_FRAMEBUFFER, m_glesMSAAFramebuffer);
		glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, m_glesMSAAColorBuffer);
		glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, m_glesMSAADepth);

		const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
		if(status != GL_FRAMEBUFFER_COMPLETE) {
			LogError << "MSAA framebuffer is incomplete (status " << status
			         << "), rendering without antialiasing";
			m_glesMSAAFailed = true;
			destroyMultisampleFramebuffer();
			return false;
		}

		m_glesMSAASamples = GLsizei(std::max(GLint(samples), actualSamples));
		m_glesMSAASize = size;
		m_MSAALevel = int(m_glesMSAASamples);

		LogInfo << "Using " << m_glesMSAASamples << "x MSAA (multisampled framebuffer, glBlitFramebuffer resolve) at "
		        << size.x << "x" << size.y;

		return true;
	}

	// Single-sampled color texture: the samples are resolved into it in tile memory
	glGenTextures(1, &m_glesMSAAColor);
	glActiveTexture(GL_TEXTURE0 + glesCopyTextureUnit);
	glBindTexture(GL_TEXTURE_2D, m_glesMSAAColor);
	glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, size.x, size.y);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
	glBindTexture(GL_TEXTURE_2D, GL_NONE);
	glActiveTexture(GL_TEXTURE0);

	// Multisampled depth that only ever lives in tile memory
	glGenRenderbuffers(1, &m_glesMSAADepth);
	glBindRenderbuffer(GL_RENDERBUFFER, m_glesMSAADepth);
	glRenderbufferStorageMultisampleEXT(GL_RENDERBUFFER, samples, m_glesDepthFormat, size.x, size.y);
	// Drivers round the sample count up to one they support (Mali has no 2x MSAA).
	GLint actualSamples = 0;
	glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_SAMPLES, &actualSamples);
	glBindRenderbuffer(GL_RENDERBUFFER, GL_NONE);

	glGenFramebuffers(1, &m_glesMSAAFramebuffer);
	glBindFramebuffer(GL_FRAMEBUFFER, m_glesMSAAFramebuffer);
	glFramebufferTexture2DMultisampleEXT(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
	                                     m_glesMSAAColor, 0, samples);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, m_glesMSAADepth);

	const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
	if(status != GL_FRAMEBUFFER_COMPLETE) {
		LogError << "MSAA framebuffer is incomplete (status " << status
		         << "), rendering without antialiasing";
		m_glesMSAAFailed = true;
		destroyMultisampleFramebuffer();
		return false;
	}

	m_glesMSAASamples = GLsizei(std::max(GLint(samples), actualSamples));
	m_glesMSAASize = size;
	m_MSAALevel = int(m_glesMSAASamples);

	const bool blit = createMultisampleResolveFramebuffer();
	glBindFramebuffer(GL_FRAMEBUFFER, m_glesMSAAFramebuffer);

	LogInfo << "Using " << m_glesMSAASamples << "x MSAA (GL_EXT_multisampled_render_to_texture, "
	        << (blit ? "glBlitFramebuffer" : "copy program") << " into the window) at "
	        << size.x << "x" << size.y;

	return true;
}

bool OpenGLRenderer::createMultisampleResolveFramebuffer() {

	m_glesMSAAColorBlitVerified = false;

	/*
	 * A single-sampled framebuffer around the resolved texture, blitted into the window
	 * instead of drawing it with the copy program. The texture stays the only image: a
	 * framebuffer object has no storage of its own.
	 *
	 * Both sides are single-sampled, so this is a plain OpenGL ES 3.0 copy and not a
	 * multisample resolve: the formats do not have to be identical (an RGB8 window drops the
	 * alpha like the copy draw does), and nothing depends on how
	 * GL_EXT_multisampled_render_to_texture defines reads from its own framebuffer.
	 * Blits skip dithering, which the copy draw applies to RGB565 windows: those keep it.
	 */
	if(!glBlitFramebuffer || m_glesMSAAColorBlitFailed
	   || m_glesWindowColorFormat == GL_RGB565) {
		return false;
	}

	// The draw framebuffer of a blit must not be multisampled
	glBindFramebuffer(GL_FRAMEBUFFER, GL_NONE);
	GLint windowSampleBuffers = 0;
	glGetIntegerv(GL_SAMPLE_BUFFERS, &windowSampleBuffers);
	if(windowSampleBuffers != 0) {
		LogInfo << "MSAA: the window is multisampled, copying the resolved image with the copy program";
		m_glesMSAAColorBlitFailed = true;
		return false;
	}

	glGenFramebuffers(1, &m_glesMSAAResolveFramebuffer);
	glBindFramebuffer(GL_FRAMEBUFFER, m_glesMSAAResolveFramebuffer);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, m_glesMSAAColor, 0);
	const GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
	glBindFramebuffer(GL_FRAMEBUFFER, GL_NONE);
	if(status != GL_FRAMEBUFFER_COMPLETE) {
		LogWarning << "MSAA resolve framebuffer is incomplete (status " << status
		           << "), copying the resolved image with the copy program";
		glDeleteFramebuffers(1, &m_glesMSAAResolveFramebuffer);
		m_glesMSAAResolveFramebuffer = 0;
		m_glesMSAAColorBlitFailed = true;
		return false;
	}

	return true;
}

void OpenGLRenderer::destroyMultisampleFramebuffer() {

	if(m_glesMSAAFramebuffer) {
		glBindFramebuffer(GL_FRAMEBUFFER, GL_NONE);
		glDeleteFramebuffers(1, &m_glesMSAAFramebuffer);
		m_glesMSAAFramebuffer = 0;
	}
	if(m_glesMSAAResolveFramebuffer) {
		glBindFramebuffer(GL_FRAMEBUFFER, GL_NONE);
		glDeleteFramebuffers(1, &m_glesMSAAResolveFramebuffer);
		m_glesMSAAResolveFramebuffer = 0;
	}
	if(m_glesMSAAColorBuffer) {
		glDeleteRenderbuffers(1, &m_glesMSAAColorBuffer);
		m_glesMSAAColorBuffer = 0;
	}
	if(m_glesMSAADepth) {
		glDeleteRenderbuffers(1, &m_glesMSAADepth);
		m_glesMSAADepth = 0;
	}
	if(m_glesMSAAColor) {
		glDeleteTextures(1, &m_glesMSAAColor);
		m_glesMSAAColor = 0;
	}

	m_glesMSAASamples = 0;
	m_glesMSAASize = Vec2i(0);
	m_MSAALevel = 0;
	m_hasMSAA = false;

}

void OpenGLRenderer::resolveMultisampleFramebuffer() {

	if(m_glesMSAAResolveBlit) {

		if(!m_glesPassStarted && m_glesPassCleared == 0) {
			// Nothing was drawn or cleared this frame, and the samples of the previous
			// frame were invalidated: there is nothing to resolve.
			return;
		}

		// Depth is not needed after the frame: keep it in tile memory.
		invalidateAttachments(false, false, true);

		// Resolve the whole framebuffer into the window while the render pass is still open:
		// ANGLE then adds the window as a resolve attachment of that render pass, so the
		// samples are resolved during the tile write-back and never stored. The scissor
		// test would limit the blit, the formats match (see initialize()).
		const Vec2i size = m_glesMSAASize;
		if(m_scissor.isValid()) {
			glDisable(GL_SCISSOR_TEST);
		}
		glBindFramebuffer(GL_DRAW_FRAMEBUFFER, GL_NONE);
		glBlitFramebuffer(0, 0, size.x, size.y, 0, 0, size.x, size.y, GL_COLOR_BUFFER_BIT, GL_NEAREST);
		// The samples are not needed anymore either.
		const GLenum color = GL_COLOR_ATTACHMENT0;
		glInvalidateFramebuffer(GL_READ_FRAMEBUFFER, 1, &color);
		glBindFramebuffer(GL_FRAMEBUFFER, GL_NONE);
		if(m_scissor.isValid()) {
			glEnable(GL_SCISSOR_TEST);
		}

		// Only the color is presented
		invalidateAttachments(true, false, true);

		return;
	}

	// Depth is not needed after the frame: keep it in tile memory. The color samples are
	// resolved into m_glesMSAAColor when the render pass ends with the binding change.
	invalidateAttachments(false, false, true);

	if(m_glesMSAAResolveFramebuffer && blitMultisampleColor()) {
		return;
	}

	copyMultisampleColor();

}

bool OpenGLRenderer::blitMultisampleColor() {

	// Reading the texture through another framebuffer ends the render pass of
	// m_glesMSAAFramebuffer, which resolves the samples into it.
	glBindFramebuffer(GL_READ_FRAMEBUFFER, m_glesMSAAResolveFramebuffer);
	glBindFramebuffer(GL_DRAW_FRAMEBUFFER, GL_NONE);

	// The blit covers the whole window: nothing has to be loaded from memory.
	// GL_FRAMEBUFFER invalidates the draw framebuffer.
	invalidateAttachments(true, true, true);

	const bool verify = !m_glesMSAAColorBlitVerified;
	if(verify) {
		// Validate the first blit into this window: errors of earlier calls must not count
		for(int i = 0; i < 8; i++) {
			const GLenum error = glGetError();
			if(error == GL_NO_ERROR) {
				break;
			}
			LogWarning << "GL error " << error << " before the first MSAA blit";
		}
	}

	// The scissor test would limit the blit, the viewport and masks do not apply to it.
	const Vec2i size = m_glesMSAASize;
	if(m_scissor.isValid()) {
		glDisable(GL_SCISSOR_TEST);
	}
	glBlitFramebuffer(0, 0, size.x, size.y, 0, 0, size.x, size.y, GL_COLOR_BUFFER_BIT, GL_NEAREST);
	if(m_scissor.isValid()) {
		glEnable(GL_SCISSOR_TEST);
	}

	if(verify) {
		const GLenum error = glGetError();
		if(error != GL_NO_ERROR) {
			LogWarning << "MSAA: glBlitFramebuffer into the window failed (GL error " << error
			           << "), copying the resolved image with the copy program";
			glBindFramebuffer(GL_FRAMEBUFFER, GL_NONE);
			glDeleteFramebuffers(1, &m_glesMSAAResolveFramebuffer);
			m_glesMSAAResolveFramebuffer = 0;
			m_glesMSAAColorBlitFailed = true;
			return false;
		}
		m_glesMSAAColorBlitVerified = true;
	}

	// Only the color is presented
	invalidateAttachments(true, false, true);

	return true;
}

void OpenGLRenderer::copyMultisampleColor() {

	glBindFramebuffer(GL_FRAMEBUFFER, GL_NONE);

	// The copy covers the whole window: nothing has to be loaded from memory.
	invalidateAttachments(true, true, true);

	const Vec2i size = m_glesMSAASize;
	glViewport(0, 0, size.x, size.y);
	if(m_scissor.isValid()) {
		glDisable(GL_SCISSOR_TEST);
	}
	if(m_glstate.getCull()) {
		glDisable(GL_CULL_FACE);
	}
	if(m_glesBlendEnabled) {
		glDisable(GL_BLEND);
	}
	if(m_glalphaToCoverage) {
		glDisable(GL_SAMPLE_ALPHA_TO_COVERAGE);
	}
	glDisable(GL_DEPTH_TEST);

	glUseProgram(m_glesCopyProgram);
	m_glesBoundProgram = m_glesCopyProgram;
	glActiveTexture(GL_TEXTURE0 + glesCopyTextureUnit);
	glBindTexture(GL_TEXTURE_2D, m_glesMSAAColor);

	resetVertexArrayState();
	bindBuffer(m_glesCopyVertices);
	glEnableVertexAttribArray(0);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, nullptr);

	glDrawArrays(GL_TRIANGLES, 0, 3);

	// Only the color is presented
	invalidateAttachments(true, false, true);

	// Restore the state the renderer expects
	glBindTexture(GL_TEXTURE_2D, GL_NONE);
	glActiveTexture(GL_TEXTURE0);
	resetVertexArrayState();
	glEnable(GL_DEPTH_TEST);
	if(m_glalphaToCoverage) {
		glEnable(GL_SAMPLE_ALPHA_TO_COVERAGE);
	}
	if(m_glesBlendEnabled) {
		glEnable(GL_BLEND);
	}
	if(m_glstate.getCull()) {
		glEnable(GL_CULL_FACE);
	}
	if(m_scissor.isValid()) {
		glEnable(GL_SCISSOR_TEST);
	}
	if(viewport.width() > 0 && viewport.height() > 0) {
		glViewport(viewport.left, size.y - viewport.bottom, viewport.width(), viewport.height());
	}

}

#endif

