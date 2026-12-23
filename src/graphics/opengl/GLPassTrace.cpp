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

// The pass tracer of the OpenGL ES renderer: see GLPassTrace.h (a port of Doom 3 BFG's PassTrace_GL.inc, with
// FTEQW's upload counting and ANGLE counter dump).

#include "graphics/opengl/GLPassTrace.h"

#ifdef ANDROID

#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include <dlfcn.h>
#include <pthread.h>

#include "graphics/opengl/OpenGLUtil.h"
#include "io/log/Logger.h"

namespace gl_passtrace {

namespace {

// the settings: the environment at the start, then the console
bool g_settingsRead = false;
int g_traceFrames = 0;		// passtrace N: a report every N frames, 0 off
bool g_traceAngle = false;	// passtrace_angle
int g_angleCounters = 0;	// anglecounters N

void readSettings() {
	if(g_settingsRead) {
		return;
	}
	g_settingsRead = true;
	if(const char * v = std::getenv("ARX_PASSTRACE")) {
		g_traceFrames = std::max(0, std::atoi(v));
	}
	if(const char * v = std::getenv("ARX_PASSTRACE_ANGLE")) {
		g_traceAngle = std::atoi(v) != 0;
	}
	if(const char * v = std::getenv("ARX_ANGLECOUNTERS")) {
		g_angleCounters = std::max(0, std::atoi(v));
	}
}

std::string format(const char * fmt, ...) {
	char line[1024];
	va_list args;
	va_start(args, fmt);
	int n = std::vsnprintf(line, sizeof(line), fmt, args);
	va_end(args);
	if(n < 0) {
		return std::string();
	}
	return std::string(line, std::min<size_t>(size_t(n), sizeof(line) - 1));
}

enum { PT_C0, PT_C1, PT_C2, PT_DS, PT_NUM_ATT };
const char * const ptAttName[PT_NUM_ATT] = { "c0", "c1", "c2", "ds" };

struct ptAttachment_t {
	bool present = false;
	bool invalid = false; // invalidated (or never drawn) since its last pass: the next one need not load it
	int bytes = 4;        // a pixel of it in memory (its format; a multisampled renderbuffer's samples too)
};

struct ptFrameBuffer_t {
	ptAttachment_t att[PT_NUM_ATT];
	bool stencil = true; //!< the depth attachment has stencil too: a clear of depth alone leaves it to load
};

struct ptPass_t {
	bool live = false;
	GLuint fb = 0;
	int w = 0, h = 0, draws = 0;
	bool touched = false;
	bool load[PT_NUM_ATT] = {}, store[PT_NUM_ATT] = {};
};

// the uploads a frame
enum {
	PTU_BUFFERDATA, PTU_BUFFERSUBDATA, PTU_MAPRANGE, PTU_MAP, PTU_UNMAP, PTU_FLUSHMAPPED, PTU_FENCEWAIT,
	PTU_FENCEFLUSHBIT, PTU_COPYBUFFER, PTU_BUFFERSTORAGE, PTU_TEXIMAGE, PTU_TEXSUBIMAGE, PTU_COMPRESSED,
	PTU_TEXSTORAGE, PTU_MIPMAP, PTU_NUM
};
const char * const ptUploadName[PTU_NUM] = {
	"BufferData", "BufferSubData", "MapBufferRange", "MapBuffer", "UnmapBuffer", "FlushMappedBufferRange",
	"FenceWaits", "WaitsWithFlushBit", "CopyBufferSubData", "BufferStorage", "TexImage", "TexSubImage",
	"CompressedTex(Sub)Image", "TexStorage", "GenerateMipmap"
};

struct ptWindow_t {
	int frames = 0;
	int minPasses = 0, maxPasses = 0, minLoads = 0, maxLoads = 0, maxColorLoads = 0, maxDepthLoads = 0;
	double loadMB = 0, storeMB = 0, copyMB = 0;
	long long draws = 0, multiDraws = 0, multiDrawParts = 0, sameStateDraws = 0;
	int maxDraws = 0;
	int uploads[PTU_NUM] = {}, maxUploads[PTU_NUM] = {};
	double uploadMB[PTU_NUM] = {};
	std::string worstText; // the passes of the frame with the most loads
	int worstLoads = -1;
	std::string lastText;
	std::string mostText;  // the passes of the first frame with the most passes
	int mostPasses = -1;
};

bool ptInstalled;
pthread_t ptThread;
std::unordered_map<GLuint, ptFrameBuffer_t> ptFrameBuffers;
std::unordered_map<GLuint, int> ptRenderbufferSamples; // the samples a renderbuffer keeps in memory (1: on the tile)
GLuint ptDrawFB, ptReadFB;
int ptViewportW, ptViewportH;
bool ptScissorOn;
int ptScissorX, ptScissorY, ptScissorW = 1 << 30, ptScissorH = 1 << 30;
bool ptDepthMask = true, ptColorMask = true;
ptPass_t ptPass;
std::string ptFrameText;
int ptFramePasses, ptFrameLoads, ptFrameColorLoads, ptFrameDepthLoads;
double ptFrameLoadMB, ptFrameStoreMB, ptFrameCopyMB;
int ptFrameDraws, ptFrameMultiDraws, ptFrameMultiDrawParts;
// draws right after a draw with the same state (program, textures, uniforms, blending, depth, culling, vertex arrays,
// element and uniform buffers, framebuffer): the most a multi draw could merge
int ptFrameSameStateDraws;
bool ptDrawStateChanged = true;
int ptFrameUploads[PTU_NUM];
double ptFrameUploadMB[PTU_NUM];
ptWindow_t ptWin;
int ptLastReportedPasses = -1;
bool ptAngleCalls; // passtrace_angle in effect (ANGLE's counters found)

inline bool PT_Ours() {
	return pthread_equal(pthread_self(), ptThread) != 0;
}

// the samples a renderbuffer keeps in memory: what the tracer saw it made with, else asked of GL (real storage
// where EXT_multisampled_render_to_texture is missing)
int PT_RenderbufferSamples(GLuint name) {
	auto it = ptRenderbufferSamples.find(name);
	if(it != ptRenderbufferSamples.end()) {
		return it->second;
	}
	if(GLAD_GL_EXT_multisampled_render_to_texture || !glad_glGetRenderbufferParameteriv) {
		return 1;
	}
	GLint bound = 0, samples = 0;
	glad_glGetIntegerv(GL_RENDERBUFFER_BINDING, &bound);
	glad_glBindRenderbuffer(GL_RENDERBUFFER, name);
	glad_glGetRenderbufferParameteriv(GL_RENDERBUFFER, GL_RENDERBUFFER_SAMPLES, &samples);
	glad_glBindRenderbuffer(GL_RENDERBUFFER, GLuint(bound));
	return std::max(1, int(samples));
}

// the bytes a pixel of what is attached at k of the framebuffer bound to target: its components' bits rounded up
// to a power of two, times the samples of a renderbuffer stored with them; 0 nothing attached. stencil: the
// depth attachment point has stencil too
int PT_AttachmentBytes(GLenum target, int k, bool * stencil = nullptr) {
	if(!glad_glGetFramebufferAttachmentParameteriv) {
		return 4;
	}
	GLenum point = k == PT_DS ? GL_DEPTH_ATTACHMENT : GLenum(GL_COLOR_ATTACHMENT0 + k);
	GLint type = GL_NONE;
	glad_glGetFramebufferAttachmentParameteriv(target, point, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE, &type);
	GLint stencilType = GL_NONE;
	if(k == PT_DS) {
		glad_glGetFramebufferAttachmentParameteriv(target, GL_STENCIL_ATTACHMENT, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE,
		                                           &stencilType);
		if(stencil) {
			*stencil = stencilType != GL_NONE;
		}
		if(type == GL_NONE) {
			type = stencilType;
			point = GL_STENCIL_ATTACHMENT;
		}
	}
	if(type == GL_NONE) {
		return 0;
	}
	GLint bits = 0, v = 0;
	if(k == PT_DS) {
		if(point == GL_DEPTH_ATTACHMENT) {
			glad_glGetFramebufferAttachmentParameteriv(target, GL_DEPTH_ATTACHMENT, GL_FRAMEBUFFER_ATTACHMENT_DEPTH_SIZE, &v);
			bits += v;
		}
		if(stencilType != GL_NONE) {
			v = 0;
			glad_glGetFramebufferAttachmentParameteriv(target, GL_STENCIL_ATTACHMENT,
			                                           GL_FRAMEBUFFER_ATTACHMENT_STENCIL_SIZE, &v);
			bits += v;
		}
	} else {
		static const GLenum sizes[] = { GL_FRAMEBUFFER_ATTACHMENT_RED_SIZE, GL_FRAMEBUFFER_ATTACHMENT_GREEN_SIZE,
		                                GL_FRAMEBUFFER_ATTACHMENT_BLUE_SIZE, GL_FRAMEBUFFER_ATTACHMENT_ALPHA_SIZE };
		for(GLenum q : sizes) {
			v = 0;
			glad_glGetFramebufferAttachmentParameteriv(target, point, q, &v);
			bits += v;
		}
	}
	int bytes = 1;
	while(bytes * 8 < bits) {
		bytes *= 2;
	}
	if(type == GL_RENDERBUFFER) {
		GLint name = 0;
		glad_glGetFramebufferAttachmentParameteriv(target, point, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME, &name);
		bytes *= PT_RenderbufferSamples(GLuint(name));
	}
	return bytes;
}

// a texture's bytes a texel (bound for the question, then the old binding back): 4 when GL can't tell
int PT_TextureBytes(GLuint texture) {
	if(!glad_glGetTexLevelParameteriv) {
		return 4;
	}
	GLint old = 0, bits = 0, v = 0;
	glad_glGetIntegerv(GL_TEXTURE_BINDING_2D, &old);
	glad_glBindTexture(GL_TEXTURE_2D, texture);
	static const GLenum sizes[] = { GL_TEXTURE_RED_SIZE, GL_TEXTURE_GREEN_SIZE, GL_TEXTURE_BLUE_SIZE,
	                                GL_TEXTURE_ALPHA_SIZE, GL_TEXTURE_DEPTH_SIZE, GL_TEXTURE_STENCIL_SIZE };
	for(GLenum q : sizes) {
		v = 0;
		glad_glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, q, &v);
		bits += v;
	}
	glad_glBindTexture(GL_TEXTURE_2D, GLuint(old));
	if(bits <= 0) {
		return 4;
	}
	int bytes = 1;
	while(bytes * 8 < bits) {
		bytes *= 2;
	}
	return bytes;
}

// the bytes of w*h*d texels of an upload in this format and type
double PT_UploadMB(GLenum format, GLenum type, GLsizei w, GLsizei h, GLsizei d) {
	int comps;
	switch(format) {
		case GL_RED: case GL_RED_INTEGER: case GL_ALPHA: case GL_LUMINANCE: case GL_DEPTH_COMPONENT: case GL_STENCIL_INDEX:
			comps = 1;
			break;
		case GL_RG: case GL_RG_INTEGER: case GL_LUMINANCE_ALPHA: case GL_DEPTH_STENCIL:
			comps = 2;
			break;
		case GL_RGB: case GL_RGB_INTEGER:
			comps = 3;
			break;
		default:
			comps = 4;
			break;
	}
	int size;
	switch(type) {
		case GL_UNSIGNED_BYTE: case GL_BYTE:
			size = comps;
			break;
		case GL_UNSIGNED_SHORT: case GL_SHORT: case GL_HALF_FLOAT: case GL_HALF_FLOAT_OES:
			size = comps * 2;
			break;
		case GL_UNSIGNED_SHORT_5_6_5: case GL_UNSIGNED_SHORT_4_4_4_4: case GL_UNSIGNED_SHORT_5_5_5_1:
			size = 2;
			break;
		case GL_UNSIGNED_INT_2_10_10_10_REV: case GL_UNSIGNED_INT_10F_11F_11F_REV: case GL_UNSIGNED_INT_5_9_9_9_REV:
		case GL_UNSIGNED_INT_24_8:
			size = 4;
			break;
		case GL_FLOAT_32_UNSIGNED_INT_24_8_REV:
			size = 8;
			break;
		default:
			size = comps * 4;
			break;
	}
	return double(w) * h * std::max(1, int(d)) * size / 1e6;
}

// where the uploads come from: the renderer's call site of each hooked function (the hook's return address), its
// module and offset in the report, for llvm-symbolizer against the unstripped library of the build
struct ptSite_t {
	int kind;
	void * site;
	int calls;
	double mb;
};
std::vector<ptSite_t> ptSites;
const size_t PT_MAX_SITES = 128;

void PT_UploadAt(int kind, double mb, void * site) {
	if(!PT_Ours()) {
		return;
	}
	ptFrameUploads[kind]++;
	ptFrameUploadMB[kind] += mb;
	for(ptSite_t & s : ptSites) {
		if(s.site == site && s.kind == kind) {
			s.calls++;
			s.mb += mb;
			return;
		}
	}
	if(ptSites.size() < PT_MAX_SITES) {
		ptSites.push_back({ kind, site, 1, mb });
	}
}
#define PT_Upload(kind, mb) PT_UploadAt(kind, mb, __builtin_return_address(0)) // (in a hook: the renderer's call)

ptFrameBuffer_t & PT_Lookup(GLuint fb) {
	auto it = ptFrameBuffers.find(fb);
	if(it != ptFrameBuffers.end()) {
		return it->second;
	}
	ptFrameBuffer_t & entry = ptFrameBuffers[fb];
	if(fb == 0) {
		// the window: color and depth/stencil, nothing of it kept from the frame before
		entry.att[PT_C0].present = entry.att[PT_DS].present = true;
		entry.att[PT_C0].invalid = entry.att[PT_DS].invalid = true;
	} else if(fb == ptDrawFB && glad_glGetFramebufferAttachmentParameteriv) {
		// made before the tracer started: what is attached, asked once (it is bound now)
		for(int i = 0; i < PT_NUM_ATT; i++) {
			const int bytes = PT_AttachmentBytes(GL_DRAW_FRAMEBUFFER, i, i == PT_DS ? &entry.stencil : nullptr);
			entry.att[i].present = bytes > 0;
			if(bytes > 0) {
				entry.att[i].bytes = bytes;
			}
		}
	}
	return entry;
}

void PT_EndPass(const char * why) {
	if(!ptPass.live) {
		return;
	}
	ptPass.live = false;
	if(!ptPass.draws && !ptPass.touched) {
		return;
	}
	ptFrameBuffer_t & fb = PT_Lookup(ptPass.fb);
	const double pixels = double(ptPass.w) * ptPass.h / 1e6;
	std::string line = format("  fbo %u %dx%d draws %d", ptPass.fb, ptPass.w, ptPass.h, ptPass.draws);
	for(int i = 0; i < PT_NUM_ATT; i++) {
		if(!fb.att[i].present) {
			continue;
		}
		if(ptPass.load[i]) {
			line += format(" LOAD-%s/%d", ptAttName[i], fb.att[i].bytes);
			ptFrameLoads++;
			(i == PT_DS ? ptFrameDepthLoads : ptFrameColorLoads)++;
			ptFrameLoadMB += pixels * fb.att[i].bytes;
		}
		if(ptPass.store[i]) {
			line += format(" store-%s/%d", ptAttName[i], fb.att[i].bytes);
			ptFrameStoreMB += pixels * fb.att[i].bytes;
		}
	}
	line += format(" (%s)\n", why);
	ptFrameText += line;
	ptFramePasses++;
}

void PT_BeginPass() {
	if(ptPass.live) {
		return;
	}
	ptPass = ptPass_t();
	ptPass.live = true;
	ptPass.fb = ptDrawFB;
	if(ptAngleCalls) {
		ptFrameText += format("  [a pass of fbo %u begins]\n", ptDrawFB);
	}
	ptPass.w = ptViewportW;
	ptPass.h = ptViewportH;
	ptFrameBuffer_t & fb = PT_Lookup(ptDrawFB);
	for(int i = 0; i < PT_NUM_ATT; i++) {
		ptPass.load[i] = fb.att[i].present && !fb.att[i].invalid;
		ptPass.store[i] = fb.att[i].present;
		fb.att[i].invalid = false;
	}
}

void PT_Draw(int parts = 0) {
	if(!PT_Ours()) {
		return;
	}
	PT_BeginPass();
	if(!ptPass.draws && !ptPass.touched) {
		ptPass.w = ptViewportW;
		ptPass.h = ptViewportH;
	} else {
		ptPass.w = std::max(ptPass.w, ptViewportW);
		ptPass.h = std::max(ptPass.h, ptViewportH);
	}
	ptPass.draws++;
	ptFrameDraws++;
	if(!ptDrawStateChanged && ptPass.draws > 1) {
		ptFrameSameStateDraws++;
	}
	ptDrawStateChanged = false;
	if(parts > 0) {
		ptFrameMultiDraws++;
		ptFrameMultiDrawParts += parts;
	}
}

void PT_End(const char * why) {
	if(PT_Ours()) {
		PT_EndPass(why);
	}
}

bool PT_FullScissor() {
	return !ptScissorOn || (ptScissorX <= 0 && ptScissorY <= 0 && ptScissorX + ptScissorW >= ptViewportW
	                        && ptScissorY + ptScissorH >= ptViewportH);
}

int PT_AttachmentIndex(GLenum a) {
	if(a == GL_DEPTH_ATTACHMENT || a == GL_STENCIL_ATTACHMENT || a == GL_DEPTH_STENCIL_ATTACHMENT
	   || a == GL_DEPTH || a == GL_STENCIL) {
		return PT_DS;
	}
	if(a == GL_COLOR) {
		return PT_C0; // the window's color
	}
	if(a >= GL_COLOR_ATTACHMENT0 && a <= GL_COLOR_ATTACHMENT0 + 2) {
		return int(a - GL_COLOR_ATTACHMENT0);
	}
	return -1;
}

void PT_Invalidate(GLenum target, GLsizei count, const GLenum * attachments) {
	if(!PT_Ours()) {
		return;
	}
	const GLuint id = target == GL_READ_FRAMEBUFFER ? ptReadFB : ptDrawFB;
	ptFrameBuffer_t & fb = PT_Lookup(id);
	const bool drawn = ptPass.live && ptPass.fb == id && (ptPass.draws || ptPass.touched);
	for(GLsizei i = 0; i < count; i++) {
		const int k = PT_AttachmentIndex(attachments[i]);
		if(k < 0) {
			continue;
		}
		fb.att[k].invalid = true;
		if(drawn) {
			ptPass.store[k] = false;
		} else if(ptPass.live && ptPass.fb == id) {
			ptPass.load[k] = false;
		}
	}
}

// after the attach call: the bytes of what is attached now
void PT_AttachBytes(GLenum target, GLenum attachment) {
	if(!PT_Ours()) {
		return;
	}
	const GLuint id = target == GL_READ_FRAMEBUFFER ? ptReadFB : ptDrawFB;
	const bool depth = attachment == GL_DEPTH_ATTACHMENT || attachment == GL_STENCIL_ATTACHMENT
	                   || attachment == GL_DEPTH_STENCIL_ATTACHMENT;
	const int k = depth ? int(PT_DS) : int(attachment - GL_COLOR_ATTACHMENT0);
	if(k < 0 || k >= PT_NUM_ATT || (!depth && k >= PT_DS)) {
		return;
	}
	bool stencil = false;
	const int bytes = PT_AttachmentBytes(target == GL_FRAMEBUFFER ? GL_DRAW_FRAMEBUFFER : target, k, &stencil);
	ptFrameBuffer_t & fb = PT_Lookup(id);
	if(depth) {
		fb.stencil = stencil;
	}
	fb.att[k].present = bytes > 0;
	if(bytes > 0) {
		fb.att[k].bytes = bytes;
	}
}

void PT_Attach(GLenum target, GLenum attachment) {
	if(!PT_Ours()) {
		return;
	}
	const GLuint id = target == GL_READ_FRAMEBUFFER ? ptReadFB : ptDrawFB;
	if(ptPass.live && ptPass.fb == id) {
		PT_EndPass("attach");
	}
	ptFrameBuffer_t & fb = PT_Lookup(id);
	const bool depth = attachment == GL_DEPTH_ATTACHMENT || attachment == GL_STENCIL_ATTACHMENT
	                   || attachment == GL_DEPTH_STENCIL_ATTACHMENT;
	for(int k = 0; k < PT_NUM_ATT; k++) {
		if((k == PT_DS && depth) || (k < PT_DS && attachment == GLenum(GL_COLOR_ATTACHMENT0 + k))) {
			fb.att[k].present = true;
			fb.att[k].invalid = false;
		}
	}
}

//==========================================================================
// ANGLE's counters (GL_AMD_performance_monitor): ANGLE has one group, monitor 0 only, and keeps its counters up
// to date while a monitor is begun. The pass trace's own few of them (the frame's, and around every call with
// passtrace_angle) and anglecounters' all of them come from one reading.
//==========================================================================

struct ptAngleCounter_t {
	const char * name;
	bool perFrame; // ANGLE resets it at every present, the others keep growing
	int index;
	uint64_t last;
	bool haveLast;
	uint64_t sum, max;
};
ptAngleCounter_t ptAngleCounters[] = {
	{ "renderPasses", true, -1, 0, false, 0, 0 }, { "colorLoadOpLoads", false, -1, 0, false, 0, 0 },
	{ "depthLoadOpLoads", false, -1, 0, false, 0, 0 }, { "stencilLoadOpLoads", false, -1, 0, false, 0, 0 },
	{ "colorAttachmentUnresolves", false, -1, 0, false, 0, 0 }, { "depthAttachmentUnresolves", false, -1, 0, false, 0, 0 },
	{ "stencilAttachmentUnresolves", false, -1, 0, false, 0, 0 }, { "colorStoreOpStores", false, -1, 0, false, 0, 0 },
	{ "depthStoreOpStores", false, -1, 0, false, 0, 0 }
};
// passtrace_angle: these first four around every traced call, in this order
enum { PT_ANGLE_PASSES, PT_ANGLE_COLOR_LOADS, PT_ANGLE_DEPTH_LOADS, PT_ANGLE_STENCIL_LOADS, PT_ANGLE_CALL_COUNTERS };

struct ptTriplet_t {
	uint32_t group, counter;
	uint64_t value;
};

bool ptPerfLoaded, ptPerfOk, ptMonitorOn;
bool ptAngle; // the pass trace's counters found and the monitor begun
std::vector<uint8_t> ptPerfResults;
int ptPerfCount; // triplets of the last reading
GLuint ptPerfCallSize; // the result size read once, for the readings around every call
uint64_t ptAngleCallLast[PT_ANGLE_CALL_COUNTERS];
bool ptAngleCallHave;
long long ptFrameAnglePasses;

// anglecounters: every counter of every group
struct ptCounter_t {
	GLuint group, counter;
	char name[96];
	bool perFrame;
	bool haveLast;
	uint64_t last, sum;
};
std::vector<ptCounter_t> ptAllCounters;
bool ptAllSetup; // enumerated for this context (there may be none)
int ptAllFrames;

// the entry points, once a context: false when this is not ANGLE or it has no performance monitor
bool PT_PerfLoad() {
	if(ptPerfLoaded) {
		return ptPerfOk;
	}
	ptPerfLoaded = true;
	const char * renderer = reinterpret_cast<const char *>(glad_glGetString(GL_RENDERER));
	ptPerfOk = renderer && std::strstr(renderer, "ANGLE") && GLAD_GL_AMD_performance_monitor
	           && glad_glGetPerfMonitorCountersAMD && glad_glGetPerfMonitorCounterStringAMD
	           && glad_glBeginPerfMonitorAMD && glad_glGetPerfMonitorCounterDataAMD;
	return ptPerfOk;
}

void PT_MonitorBegin() {
	if(ptMonitorOn || !ptPerfOk) {
		return;
	}
	glad_glBeginPerfMonitorAMD(0);
	while(glad_glGetError() != GL_NO_ERROR) { }
	ptMonitorOn = true;
}

// the counter's name: from the zeroed buffer, not the length (ANGLE's is one short)
void PT_CounterName(GLuint group, GLuint counter, char * name, size_t size) {
	GLsizei length = 0;
	std::memset(name, 0, size);
	glad_glGetPerfMonitorCounterStringAMD(group, counter, GLsizei(size - 1), &length, name);
	name[size - 1] = 0;
}

// the counters as they are now into ptPerfResults (size 0: asked first); false when the monitor gave nothing
bool PT_PerfRead(GLuint size) {
	GLint written = 0;
	if(size == 0) {
		glad_glGetPerfMonitorCounterDataAMD(0, GL_PERFMON_RESULT_SIZE_AMD, sizeof(size), &size, &written);
		if(size == 0 || size > (1u << 20)) {
			return false;
		}
	}
	ptPerfResults.resize(size);
	written = 0;
	glad_glGetPerfMonitorCounterDataAMD(0, GL_PERFMON_RESULT_AMD, GLsizei(size),
	                                    reinterpret_cast<GLuint *>(ptPerfResults.data()), &written);
	ptPerfCount = written > 0 ? int(std::min<size_t>(size_t(written), size) / sizeof(ptTriplet_t)) : 0;
	return ptPerfCount > 0;
}

const ptTriplet_t * PT_Triplets() {
	return reinterpret_cast<const ptTriplet_t *>(ptPerfResults.data());
}

void PT_InitAngle() {
	ptAngle = false;
	if(!PT_PerfLoad()) {
		return;
	}
	GLint num = 0, maxActive = 0;
	glad_glGetPerfMonitorCountersAMD(0, &num, &maxActive, 0, nullptr);
	if(num <= 0 || num > 1024) {
		return;
	}
	std::vector<GLuint> ids(num);
	glad_glGetPerfMonitorCountersAMD(0, &num, &maxActive, num, ids.data());
	for(ptAngleCounter_t & c : ptAngleCounters) {
		c.index = -1;
		c.last = c.sum = c.max = 0;
		c.haveLast = false;
	}
	for(GLint i = 0; i < num; i++) {
		char name[96];
		PT_CounterName(0, ids[i], name, sizeof(name));
		for(ptAngleCounter_t & c : ptAngleCounters) {
			if(!std::strcmp(c.name, name)) {
				c.index = int(ids[i]);
			}
		}
	}
	PT_MonitorBegin();
	ptPerfCallSize = 0;
	GLint written = 0;
	glad_glGetPerfMonitorCounterDataAMD(0, GL_PERFMON_RESULT_SIZE_AMD, sizeof(ptPerfCallSize), &ptPerfCallSize, &written);
	if(ptPerfCallSize > (1u << 20)) {
		ptPerfCallSize = 0;
	}
	ptAngleCallHave = false;
	ptAngle = true;
}

void PT_InitAllCounters() {
	static const char * const perFrame[] = { "renderPasses", "writeDescriptorSets", "flushedOutsideRenderPassCommandBuffers",
	                                         "resolveImageCommands", "descriptorSetAllocations" };
	ptAllSetup = true;
	ptAllCounters.clear();
	ptAllFrames = 0;
	if(!PT_PerfLoad()) {
		LogInfo << "anglecounters: this context is not ANGLE with GL_AMD_performance_monitor";
		return;
	}
	GLint numGroups = 0;
	if(glad_glGetPerfMonitorGroupsAMD) {
		glad_glGetPerfMonitorGroupsAMD(&numGroups, 0, nullptr);
	}
	std::vector<GLuint> groups;
	if(numGroups <= 0) {
		groups.push_back(0); // (ANGLE: the one group, 0)
	} else {
		groups.resize(std::min(numGroups, 64));
		glad_glGetPerfMonitorGroupsAMD(&numGroups, GLsizei(groups.size()), groups.data());
		groups.resize(std::min<size_t>(size_t(std::max(numGroups, 0)), groups.size()));
	}
	for(GLuint group : groups) {
		GLint num = 0, maxActive = 0;
		glad_glGetPerfMonitorCountersAMD(group, &num, &maxActive, 0, nullptr);
		if(num <= 0 || num > 1024) {
			continue;
		}
		std::vector<GLuint> ids(num);
		glad_glGetPerfMonitorCountersAMD(group, &num, &maxActive, num, ids.data());
		for(GLint i = 0; i < num; i++) {
			ptCounter_t c = {};
			c.group = group;
			c.counter = ids[i];
			PT_CounterName(group, ids[i], c.name, sizeof(c.name));
			if(!c.name[0]) {
				std::snprintf(c.name, sizeof(c.name), "group %u counter %u", group, ids[i]);
			}
			for(const char * p : perFrame) {
				if(!std::strcmp(c.name, p)) {
					c.perFrame = true;
				}
			}
			ptAllCounters.push_back(c);
		}
	}
	PT_MonitorBegin();
	LogInfo << "anglecounters: " << ptAllCounters.size() << " counters in " << groups.size() << " groups";
}

// the frame's end: the pass trace's counters
void PT_ReadAngle() {
	const ptTriplet_t * t = PT_Triplets();
	for(int i = 0; i < ptPerfCount; i++) {
		for(ptAngleCounter_t & c : ptAngleCounters) {
			if(t[i].group != 0 || c.index != int(t[i].counter)) {
				continue;
			}
			const uint64_t frame = c.perFrame ? t[i].value : (c.haveLast ? t[i].value - c.last : 0);
			c.last = t[i].value;
			const bool first = !c.haveLast && !c.perFrame;
			c.haveLast = true;
			if(first) {
				continue;
			}
			c.sum += frame;
			c.max = std::max(c.max, frame);
		}
	}
}

// the frame's end: all counters, every anglecounters frames their report
void PT_AllCounters() {
	const ptTriplet_t * t = PT_Triplets();
	for(int i = 0; i < ptPerfCount; i++) {
		for(ptCounter_t & k : ptAllCounters) {
			if(k.group != t[i].group || k.counter != t[i].counter) {
				continue;
			}
			const uint64_t value = t[i].value;
			// a frame's own count, or what a growing counter gained since the last frame
			if(k.perFrame) {
				k.sum += value;
			} else if(k.haveLast) {
				k.sum += value >= k.last ? value - k.last : value;
			}
			k.haveLast = true;
			k.last = value;
			break;
		}
	}
	if(++ptAllFrames < g_angleCounters) {
		return;
	}
	LogInfo << "ANGLE counters a frame, the mean over " << ptAllFrames << " frames (the value now: a frame's for"
	        << " the ones ANGLE resets at the present, the total for the others):";
	for(ptCounter_t & k : ptAllCounters) {
		if(k.sum || k.last) {
			LogInfo << format("  %-48s %12.1f (%llu)", k.name, double(k.sum) / ptAllFrames, (unsigned long long)k.last);
		}
		k.sum = 0;
	}
	ptAllFrames = 0;
}

// passtrace_angle: the four counters now
bool PT_AngleNow(uint64_t now[PT_ANGLE_CALL_COUNTERS]) {
	if(ptPerfCallSize == 0 || !PT_PerfRead(ptPerfCallSize)) {
		return false;
	}
	const ptTriplet_t * t = PT_Triplets();
	int found = 0;
	for(int i = 0; i < ptPerfCount; i++) {
		for(int k = 0; k < PT_ANGLE_CALL_COUNTERS; k++) {
			if(t[i].group == 0 && ptAngleCounters[k].index == int(t[i].counter)) {
				now[k] = t[i].value;
				found++;
			}
		}
	}
	return found == PT_ANGLE_CALL_COUNTERS;
}

// what ANGLE did since the last reading: "before" a call (in calls not traced), or "in" it
void PT_AngleCall(const char * name, bool in) {
	if(!ptAngleCalls || !PT_Ours()) {
		return;
	}
	uint64_t now[PT_ANGLE_CALL_COUNTERS];
	if(!PT_AngleNow(now)) {
		return;
	}
	long long d[PT_ANGLE_CALL_COUNTERS];
	bool changed = false;
	for(int k = 0; k < PT_ANGLE_CALL_COUNTERS; k++) {
		// (the render passes go back to 0 at the present, the loads keep growing)
		d[k] = !ptAngleCallHave ? 0 : now[k] >= ptAngleCallLast[k] ? (long long)(now[k] - ptAngleCallLast[k])
		                                                             : (long long)now[k];
		changed |= d[k] != 0;
		ptAngleCallLast[k] = now[k];
	}
	ptAngleCallHave = true;
	if(changed) {
		ptFrameAnglePasses += d[PT_ANGLE_PASSES];
		ptFrameText += format("  ANGLE: %lld pass begun, loads c %lld d %lld s %lld, %s %s (fbo %u)\n", d[PT_ANGLE_PASSES],
		                      d[PT_ANGLE_COLOR_LOADS], d[PT_ANGLE_DEPTH_LOADS], d[PT_ANGLE_STENCIL_LOADS],
		                      in ? "in" : "before", name, ptDrawFB);
	}
}

#define PT_CALL(name, call) do { PT_AngleCall(name, false); call; PT_AngleCall(name, true); } while(0)

//==========================================================================
// The hooks: each counts, then calls the driver's function
//==========================================================================

#define PT_REAL(name) static decltype(glad_##name) pt_real_##name

PT_REAL(glBindFramebuffer);
void APIENTRY pt_glBindFramebuffer(GLenum target, GLuint fb) {
	if(PT_Ours()) {
		if(target == GL_FRAMEBUFFER || target == GL_DRAW_FRAMEBUFFER) {
			if(fb != ptDrawFB) {
				PT_EndPass("bind");
			}
			ptDrawFB = fb;
		}
		if(target != GL_DRAW_FRAMEBUFFER) {
			ptReadFB = fb;
		}
	}
	PT_CALL("glBindFramebuffer", pt_real_glBindFramebuffer(target, fb));
	if(PT_Ours() && target != GL_READ_FRAMEBUFFER) {
		PT_Lookup(fb);
	}
}

PT_REAL(glViewport);
void APIENTRY pt_glViewport(GLint x, GLint y, GLsizei w, GLsizei h) {
	if(PT_Ours()) {
		ptViewportW = w;
		ptViewportH = h;
	}
	ptDrawStateChanged = true;
	PT_CALL("glViewport", pt_real_glViewport(x, y, w, h));
}

PT_REAL(glScissor);
void APIENTRY pt_glScissor(GLint x, GLint y, GLsizei w, GLsizei h) {
	if(PT_Ours()) {
		ptScissorX = x;
		ptScissorY = y;
		ptScissorW = w;
		ptScissorH = h;
	}
	ptDrawStateChanged = true;
	PT_CALL("glScissor", pt_real_glScissor(x, y, w, h));
}

PT_REAL(glEnable);
void APIENTRY pt_glEnable(GLenum cap) {
	if(cap == GL_SCISSOR_TEST && PT_Ours()) {
		ptScissorOn = true;
	}
	ptDrawStateChanged = true;
	PT_CALL("glEnable", pt_real_glEnable(cap));
}

PT_REAL(glDisable);
void APIENTRY pt_glDisable(GLenum cap) {
	if(cap == GL_SCISSOR_TEST && PT_Ours()) {
		ptScissorOn = false;
	}
	ptDrawStateChanged = true;
	PT_CALL("glDisable", pt_real_glDisable(cap));
}

PT_REAL(glDepthMask);
void APIENTRY pt_glDepthMask(GLboolean m) {
	if(PT_Ours()) {
		ptDepthMask = m != GL_FALSE;
	}
	ptDrawStateChanged = true;
	PT_CALL("glDepthMask", pt_real_glDepthMask(m));
}

PT_REAL(glColorMask);
void APIENTRY pt_glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) {
	if(PT_Ours()) {
		ptColorMask = r && g && b && a;
	}
	ptDrawStateChanged = true;
	PT_CALL("glColorMask", pt_real_glColorMask(r, g, b, a));
}

// a clear of whole attachments before any draw of the pass: they are not loaded (depth: with the stencil, if the
// attachment has it)
void PT_Clear(bool color, bool depth, bool stencil) {
	if(!PT_Ours()) {
		return;
	}
	PT_BeginPass();
	if(PT_FullScissor() && !ptPass.draws) {
		if(color && ptColorMask) {
			ptPass.load[PT_C0] = ptPass.load[PT_C1] = ptPass.load[PT_C2] = false;
		}
		if(depth && ptDepthMask && (stencil || !PT_Lookup(ptDrawFB).stencil)) {
			ptPass.load[PT_DS] = false;
		}
	}
	ptPass.touched = true;
}

PT_REAL(glClear);
void APIENTRY pt_glClear(GLbitfield mask) {
	PT_Clear((mask & GL_COLOR_BUFFER_BIT) != 0, (mask & GL_DEPTH_BUFFER_BIT) != 0, (mask & GL_STENCIL_BUFFER_BIT) != 0);
	PT_CALL("glClear", pt_real_glClear(mask));
}

PT_REAL(glClearBufferfv);
void APIENTRY pt_glClearBufferfv(GLenum buffer, GLint drawbuffer, const GLfloat * value) {
	if(PT_Ours()) {
		PT_BeginPass();
		if(buffer == GL_COLOR && PT_FullScissor() && !ptPass.draws && ptColorMask && drawbuffer >= 0 && drawbuffer < PT_DS) {
			ptPass.load[drawbuffer] = false;
		}
		ptPass.touched = true;
	}
	PT_CALL("glClearBufferfv", pt_real_glClearBufferfv(buffer, drawbuffer, value));
}

PT_REAL(glClearBufferfi);
void APIENTRY pt_glClearBufferfi(GLenum buffer, GLint drawbuffer, GLfloat depth, GLint stencil) {
	PT_Clear(false, buffer == GL_DEPTH_STENCIL, buffer == GL_DEPTH_STENCIL);
	PT_CALL("glClearBufferfi", pt_real_glClearBufferfi(buffer, drawbuffer, depth, stencil));
}

PT_REAL(glInvalidateFramebuffer);
void APIENTRY pt_glInvalidateFramebuffer(GLenum target, GLsizei n, const GLenum * a) {
	PT_Invalidate(target, n, a);
	PT_CALL("glInvalidateFramebuffer", pt_real_glInvalidateFramebuffer(target, n, a));
}

PT_REAL(glDiscardFramebufferEXT);
void APIENTRY pt_glDiscardFramebufferEXT(GLenum target, GLsizei n, const GLenum * a) {
	PT_Invalidate(target, n, a);
	PT_CALL("glDiscardFramebufferEXT", pt_real_glDiscardFramebufferEXT(target, n, a));
}

PT_REAL(glFramebufferTexture2D);
void APIENTRY pt_glFramebufferTexture2D(GLenum t, GLenum a, GLenum tt, GLuint tex, GLint l) {
	PT_Attach(t, a);
	PT_CALL("glFramebufferTexture2D", pt_real_glFramebufferTexture2D(t, a, tt, tex, l));
	PT_AttachBytes(t, a);
}

PT_REAL(glFramebufferTextureLayer);
void APIENTRY pt_glFramebufferTextureLayer(GLenum t, GLenum a, GLuint tex, GLint l, GLint layer) {
	PT_Attach(t, a);
	PT_CALL("glFramebufferTextureLayer", pt_real_glFramebufferTextureLayer(t, a, tex, l, layer));
	PT_AttachBytes(t, a);
}

PT_REAL(glFramebufferRenderbuffer);
void APIENTRY pt_glFramebufferRenderbuffer(GLenum t, GLenum a, GLenum rt, GLuint rb) {
	PT_Attach(t, a);
	PT_CALL("glFramebufferRenderbuffer", pt_real_glFramebufferRenderbuffer(t, a, rt, rb));
	PT_AttachBytes(t, a);
}

PT_REAL(glFramebufferTexture2DMultisampleEXT);
void APIENTRY pt_glFramebufferTexture2DMultisampleEXT(GLenum t, GLenum a, GLenum tt, GLuint tex, GLint l, GLsizei s) {
	PT_Attach(t, a);
	PT_CALL("glFramebufferTexture2DMultisampleEXT", pt_real_glFramebufferTexture2DMultisampleEXT(t, a, tt, tex, l, s));
	PT_AttachBytes(t, a);
}

PT_REAL(glDeleteFramebuffers);
void APIENTRY pt_glDeleteFramebuffers(GLsizei n, const GLuint * fbs) {
	if(PT_Ours()) {
		for(GLsizei i = 0; i < n; i++) {
			if(ptPass.live && ptPass.fb == fbs[i]) {
				PT_EndPass("delete");
			}
			if(fbs[i] != 0) {
				ptFrameBuffers.erase(fbs[i]);
			}
		}
	}
	PT_CALL("glDeleteFramebuffers", pt_real_glDeleteFramebuffers(n, fbs));
}

// the renderbuffers: the samples each keeps in memory (EXT_multisampled_render_to_texture's stay on the tile)
GLuint PT_BoundRenderbuffer() {
	GLint bound = 0;
	glad_glGetIntegerv(GL_RENDERBUFFER_BINDING, &bound);
	return GLuint(bound);
}

PT_REAL(glRenderbufferStorage);
void APIENTRY pt_glRenderbufferStorage(GLenum t, GLenum f, GLsizei w, GLsizei h) {
	PT_CALL("glRenderbufferStorage", pt_real_glRenderbufferStorage(t, f, w, h));
	if(PT_Ours()) {
		ptRenderbufferSamples[PT_BoundRenderbuffer()] = 1;
	}
}

PT_REAL(glRenderbufferStorageMultisample);
void APIENTRY pt_glRenderbufferStorageMultisample(GLenum t, GLsizei s, GLenum f, GLsizei w, GLsizei h) {
	PT_CALL("glRenderbufferStorageMultisample", pt_real_glRenderbufferStorageMultisample(t, s, f, w, h));
	if(PT_Ours()) {
		ptRenderbufferSamples[PT_BoundRenderbuffer()] = std::max(1, int(s));
	}
}

PT_REAL(glRenderbufferStorageMultisampleANGLE);
void APIENTRY pt_glRenderbufferStorageMultisampleANGLE(GLenum t, GLsizei s, GLenum f, GLsizei w, GLsizei h) {
	PT_CALL("glRenderbufferStorageMultisampleANGLE", pt_real_glRenderbufferStorageMultisampleANGLE(t, s, f, w, h));
	if(PT_Ours()) {
		ptRenderbufferSamples[PT_BoundRenderbuffer()] = std::max(1, int(s));
	}
}

PT_REAL(glRenderbufferStorageMultisampleEXT);
void APIENTRY pt_glRenderbufferStorageMultisampleEXT(GLenum t, GLsizei s, GLenum f, GLsizei w, GLsizei h) {
	PT_CALL("glRenderbufferStorageMultisampleEXT", pt_real_glRenderbufferStorageMultisampleEXT(t, s, f, w, h));
	if(PT_Ours()) {
		ptRenderbufferSamples[PT_BoundRenderbuffer()] = 1;
	}
}

PT_REAL(glDeleteRenderbuffers);
void APIENTRY pt_glDeleteRenderbuffers(GLsizei n, const GLuint * rbs) {
	if(PT_Ours()) {
		for(GLsizei i = 0; i < n; i++) {
			ptRenderbufferSamples.erase(rbs[i]);
		}
	}
	PT_CALL("glDeleteRenderbuffers", pt_real_glDeleteRenderbuffers(n, rbs));
}

// a blit: read and written in memory (a resolve into an open pass can stay on the tile under ANGLE: an upper bound)
void PT_Blit(const char * what, GLint a, GLint b, GLint c, GLint d, GLint e, GLint f, GLint g, GLint h, GLbitfield m) {
	if(!PT_Ours()) {
		return;
	}
	PT_EndPass(what);
	const double before = ptFrameCopyMB;
	const double src = double(std::abs(c - a)) * std::abs(d - b) / 1e6;
	const double dst = double(std::abs(g - e)) * std::abs(h - f) / 1e6;
	ptFrameBuffer_t & rf = PT_Lookup(ptReadFB);
	ptFrameBuffer_t & df = PT_Lookup(ptDrawFB);
	if(m & GL_COLOR_BUFFER_BIT) {
		ptFrameCopyMB += src * rf.att[PT_C0].bytes + dst * df.att[PT_C0].bytes;
	}
	if(m & (GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT)) {
		ptFrameCopyMB += src * rf.att[PT_DS].bytes + dst * df.att[PT_DS].bytes;
	}
	ptFrameText += format("  %s fbo %u -> %u (%.1f MB)\n", what, ptReadFB, ptDrawFB, ptFrameCopyMB - before);
}

PT_REAL(glBlitFramebuffer);
void APIENTRY pt_glBlitFramebuffer(GLint a, GLint b, GLint c, GLint d, GLint e, GLint f, GLint g, GLint h, GLbitfield m,
                                   GLenum q) {
	PT_Blit("BLIT", a, b, c, d, e, f, g, h, m);
	PT_CALL("glBlitFramebuffer", pt_real_glBlitFramebuffer(a, b, c, d, e, f, g, h, m, q));
}

PT_REAL(glBlitFramebufferANGLE);
void APIENTRY pt_glBlitFramebufferANGLE(GLint a, GLint b, GLint c, GLint d, GLint e, GLint f, GLint g, GLint h,
                                        GLbitfield m, GLenum q) {
	PT_Blit("BLIT", a, b, c, d, e, f, g, h, m);
	PT_CALL("glBlitFramebufferANGLE", pt_real_glBlitFramebufferANGLE(a, b, c, d, e, f, g, h, m, q));
}

void PT_CopyTex(GLsizei w, GLsizei h) {
	PT_End("COPYTEX");
	if(PT_Ours()) {
		const double mb = 2.0 * w * h * PT_Lookup(ptReadFB).att[PT_C0].bytes / 1e6; // read and written
		ptFrameCopyMB += mb;
		ptFrameText += format("  COPYTEX fbo %u %dx%d (%.1f MB)\n", ptReadFB, w, h, mb);
	}
}

PT_REAL(glCopyTexSubImage2D);
void APIENTRY pt_glCopyTexSubImage2D(GLenum t, GLint l, GLint x, GLint y, GLint a, GLint b, GLsizei w, GLsizei h) {
	PT_CopyTex(w, h);
	PT_CALL("glCopyTexSubImage2D", pt_real_glCopyTexSubImage2D(t, l, x, y, a, b, w, h));
}

PT_REAL(glCopyTexImage2D);
void APIENTRY pt_glCopyTexImage2D(GLenum t, GLint l, GLenum f, GLint x, GLint y, GLsizei w, GLsizei h, GLint b) {
	PT_CopyTex(w, h);
	PT_CALL("glCopyTexImage2D", pt_real_glCopyTexImage2D(t, l, f, x, y, w, h, b));
}

PT_REAL(glCopyImageSubData);
void APIENTRY pt_glCopyImageSubData(GLuint a, GLenum b, GLint c, GLint d, GLint e, GLint f, GLuint g, GLenum h, GLint i,
                                    GLint j, GLint k, GLint l, GLsizei m, GLsizei n, GLsizei o) {
	PT_End("COPYIMG");
	if(PT_Ours()) {
		const double mb = 2.0 * m * n * std::max(1, int(o)) * PT_TextureBytes(a) / 1e6; // read and written
		ptFrameCopyMB += mb;
		ptFrameText += format("  COPYIMG tex %u -> %u %dx%dx%d (%.1f MB)\n", a, g, m, n, std::max(1, int(o)), mb);
	}
	PT_CALL("glCopyImageSubData", pt_real_glCopyImageSubData(a, b, c, d, e, f, g, h, i, j, k, l, m, n, o));
}

PT_REAL(glFlush);
void APIENTRY pt_glFlush() {
	PT_End("FLUSH");
	PT_CALL("glFlush", pt_real_glFlush());
}

PT_REAL(glFinish);
void APIENTRY pt_glFinish() {
	PT_End("FINISH");
	PT_CALL("glFinish", pt_real_glFinish());
}

PT_REAL(glReadPixels);
void APIENTRY pt_glReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum t, void * p) {
	PT_End("READPIXELS");
	PT_CALL("glReadPixels", pt_real_glReadPixels(x, y, w, h, f, t, p));
}

// the draws
PT_REAL(glDrawArrays);
void APIENTRY pt_glDrawArrays(GLenum m, GLint f, GLsizei n) {
	PT_Draw();
	PT_CALL("glDrawArrays", pt_real_glDrawArrays(m, f, n));
}

PT_REAL(glDrawElements);
void APIENTRY pt_glDrawElements(GLenum m, GLsizei n, GLenum t, const void * i) {
	PT_Draw();
	PT_CALL("glDrawElements", pt_real_glDrawElements(m, n, t, i));
}

PT_REAL(glDrawRangeElements);
void APIENTRY pt_glDrawRangeElements(GLenum m, GLuint s, GLuint e, GLsizei n, GLenum t, const void * i) {
	PT_Draw();
	PT_CALL("glDrawRangeElements", pt_real_glDrawRangeElements(m, s, e, n, t, i));
}

PT_REAL(glDrawArraysInstanced);
void APIENTRY pt_glDrawArraysInstanced(GLenum m, GLint f, GLsizei n, GLsizei c) {
	PT_Draw();
	PT_CALL("glDrawArraysInstanced", pt_real_glDrawArraysInstanced(m, f, n, c));
}

PT_REAL(glDrawElementsInstanced);
void APIENTRY pt_glDrawElementsInstanced(GLenum m, GLsizei n, GLenum t, const void * i, GLsizei c) {
	PT_Draw();
	PT_CALL("glDrawElementsInstanced", pt_real_glDrawElementsInstanced(m, n, t, i, c));
}

PT_REAL(glDrawElementsBaseVertex);
void APIENTRY pt_glDrawElementsBaseVertex(GLenum m, GLsizei n, GLenum t, const void * i, GLint b) {
	PT_Draw();
	PT_CALL("glDrawElementsBaseVertex", pt_real_glDrawElementsBaseVertex(m, n, t, i, b));
}

PT_REAL(glDrawRangeElementsBaseVertex);
void APIENTRY pt_glDrawRangeElementsBaseVertex(GLenum m, GLuint s, GLuint e, GLsizei n, GLenum t, const void * i, GLint b) {
	PT_Draw();
	PT_CALL("glDrawRangeElementsBaseVertex", pt_real_glDrawRangeElementsBaseVertex(m, s, e, n, t, i, b));
}

PT_REAL(glDrawElementsInstancedBaseVertex);
void APIENTRY pt_glDrawElementsInstancedBaseVertex(GLenum m, GLsizei n, GLenum t, const void * i, GLsizei c, GLint b) {
	PT_Draw();
	PT_CALL("glDrawElementsInstancedBaseVertex", pt_real_glDrawElementsInstancedBaseVertex(m, n, t, i, c, b));
}

PT_REAL(glDrawElementsBaseVertexEXT);
void APIENTRY pt_glDrawElementsBaseVertexEXT(GLenum m, GLsizei n, GLenum t, const void * i, GLint b) {
	PT_Draw();
	PT_CALL("glDrawElementsBaseVertexEXT", pt_real_glDrawElementsBaseVertexEXT(m, n, t, i, b));
}

PT_REAL(glDrawRangeElementsBaseVertexEXT);
void APIENTRY pt_glDrawRangeElementsBaseVertexEXT(GLenum m, GLuint s, GLuint e, GLsizei n, GLenum t, const void * i,
                                                  GLint b) {
	PT_Draw();
	PT_CALL("glDrawRangeElementsBaseVertexEXT", pt_real_glDrawRangeElementsBaseVertexEXT(m, s, e, n, t, i, b));
}

PT_REAL(glDrawElementsBaseVertexOES);
void APIENTRY pt_glDrawElementsBaseVertexOES(GLenum m, GLsizei n, GLenum t, const void * i, GLint b) {
	PT_Draw();
	PT_CALL("glDrawElementsBaseVertexOES", pt_real_glDrawElementsBaseVertexOES(m, n, t, i, b));
}

PT_REAL(glDrawRangeElementsBaseVertexOES);
void APIENTRY pt_glDrawRangeElementsBaseVertexOES(GLenum m, GLuint s, GLuint e, GLsizei n, GLenum t, const void * i,
                                                  GLint b) {
	PT_Draw();
	PT_CALL("glDrawRangeElementsBaseVertexOES", pt_real_glDrawRangeElementsBaseVertexOES(m, s, e, n, t, i, b));
}

PT_REAL(glDrawElementsInstancedBaseVertexBaseInstanceEXT);
void APIENTRY pt_glDrawElementsInstancedBaseVertexBaseInstanceEXT(GLenum m, GLsizei n, GLenum t, const void * i,
                                                                  GLsizei c, GLint b, GLuint bi) {
	PT_Draw();
	PT_CALL("glDrawElementsInstancedBaseVertexBaseInstanceEXT",
	        pt_real_glDrawElementsInstancedBaseVertexBaseInstanceEXT(m, n, t, i, c, b, bi));
}

PT_REAL(glDrawArraysInstancedBaseInstanceEXT);
void APIENTRY pt_glDrawArraysInstancedBaseInstanceEXT(GLenum m, GLint f, GLsizei n, GLsizei c, GLuint bi) {
	PT_Draw();
	PT_CALL("glDrawArraysInstancedBaseInstanceEXT", pt_real_glDrawArraysInstancedBaseInstanceEXT(m, f, n, c, bi));
}

PT_REAL(glDrawElementsInstancedBaseInstanceEXT);
void APIENTRY pt_glDrawElementsInstancedBaseInstanceEXT(GLenum m, GLsizei n, GLenum t, const void * i, GLsizei c,
                                                        GLuint bi) {
	PT_Draw();
	PT_CALL("glDrawElementsInstancedBaseInstanceEXT", pt_real_glDrawElementsInstancedBaseInstanceEXT(m, n, t, i, c, bi));
}

PT_REAL(glDrawArraysIndirect);
void APIENTRY pt_glDrawArraysIndirect(GLenum m, const void * i) {
	PT_Draw();
	PT_CALL("glDrawArraysIndirect", pt_real_glDrawArraysIndirect(m, i));
}

PT_REAL(glDrawElementsIndirect);
void APIENTRY pt_glDrawElementsIndirect(GLenum m, GLenum t, const void * i) {
	PT_Draw();
	PT_CALL("glDrawElementsIndirect", pt_real_glDrawElementsIndirect(m, t, i));
}

PT_REAL(glMultiDrawElementsIndirectEXT);
void APIENTRY pt_glMultiDrawElementsIndirectEXT(GLenum m, GLenum t, const void * i, GLsizei c, GLsizei s) {
	PT_Draw(std::max(1, int(c)));
	PT_CALL("glMultiDrawElementsIndirectEXT", pt_real_glMultiDrawElementsIndirectEXT(m, t, i, c, s));
}

PT_REAL(glMultiDrawArraysIndirectEXT);
void APIENTRY pt_glMultiDrawArraysIndirectEXT(GLenum m, const void * i, GLsizei c, GLsizei s) {
	PT_Draw(std::max(1, int(c)));
	PT_CALL("glMultiDrawArraysIndirectEXT", pt_real_glMultiDrawArraysIndirectEXT(m, i, c, s));
}

PT_REAL(glMultiDrawElementsBaseVertexEXT);
void APIENTRY pt_glMultiDrawElementsBaseVertexEXT(GLenum m, const GLsizei * n, GLenum t, const void * const * i,
                                                  GLsizei c, const GLint * b) {
	PT_Draw(std::max(1, int(c)));
	PT_CALL("glMultiDrawElementsBaseVertexEXT", pt_real_glMultiDrawElementsBaseVertexEXT(m, n, t, i, c, b));
}

PT_REAL(glMultiDrawElementsEXT);
void APIENTRY pt_glMultiDrawElementsEXT(GLenum m, const GLsizei * n, GLenum t, const void * const * i, GLsizei c) {
	PT_Draw(std::max(1, int(c)));
	PT_CALL("glMultiDrawElementsEXT", pt_real_glMultiDrawElementsEXT(m, n, t, i, c));
}

PT_REAL(glMultiDrawArraysEXT);
void APIENTRY pt_glMultiDrawArraysEXT(GLenum m, const GLint * f, const GLsizei * n, GLsizei c) {
	PT_Draw(std::max(1, int(c)));
	PT_CALL("glMultiDrawArraysEXT", pt_real_glMultiDrawArraysEXT(m, f, n, c));
}

// the uploads
PT_REAL(glBufferData);
void APIENTRY pt_glBufferData(GLenum t, GLsizeiptr n, const void * p, GLenum u) {
	PT_Upload(PTU_BUFFERDATA, p ? double(n) / 1e6 : 0);
	PT_CALL("glBufferData", pt_real_glBufferData(t, n, p, u));
}

PT_REAL(glBufferSubData);
void APIENTRY pt_glBufferSubData(GLenum t, GLintptr o, GLsizeiptr n, const void * p) {
	PT_Upload(PTU_BUFFERSUBDATA, double(n) / 1e6);
	PT_CALL("glBufferSubData", pt_real_glBufferSubData(t, o, n, p));
}

PT_REAL(glBufferStorageEXT);
void APIENTRY pt_glBufferStorageEXT(GLenum t, GLsizeiptr n, const void * p, GLbitfield f) {
	PT_Upload(PTU_BUFFERSTORAGE, p ? double(n) / 1e6 : 0);
	PT_CALL("glBufferStorageEXT", pt_real_glBufferStorageEXT(t, n, p, f));
}

PT_REAL(glMapBufferRange);
void * APIENTRY pt_glMapBufferRange(GLenum t, GLintptr o, GLsizeiptr n, GLbitfield a) {
	PT_Upload(PTU_MAPRANGE, double(n) / 1e6);
	void * r;
	PT_CALL("glMapBufferRange", r = pt_real_glMapBufferRange(t, o, n, a));
	return r;
}

PT_REAL(glMapBufferRangeEXT);
void * APIENTRY pt_glMapBufferRangeEXT(GLenum t, GLintptr o, GLsizeiptr n, GLbitfield a) {
	PT_Upload(PTU_MAPRANGE, double(n) / 1e6);
	void * r;
	PT_CALL("glMapBufferRangeEXT", r = pt_real_glMapBufferRangeEXT(t, o, n, a));
	return r;
}

PT_REAL(glMapBufferOES);
void * APIENTRY pt_glMapBufferOES(GLenum t, GLenum a) {
	PT_Upload(PTU_MAP, 0);
	void * r;
	PT_CALL("glMapBufferOES", r = pt_real_glMapBufferOES(t, a));
	return r;
}

PT_REAL(glUnmapBuffer);
GLboolean APIENTRY pt_glUnmapBuffer(GLenum t) {
	PT_Upload(PTU_UNMAP, 0);
	GLboolean r;
	PT_CALL("glUnmapBuffer", r = pt_real_glUnmapBuffer(t));
	return r;
}

PT_REAL(glUnmapBufferOES);
GLboolean APIENTRY pt_glUnmapBufferOES(GLenum t) {
	PT_Upload(PTU_UNMAP, 0);
	GLboolean r;
	PT_CALL("glUnmapBufferOES", r = pt_real_glUnmapBufferOES(t));
	return r;
}

// the persistent streams: their explicit flushes, the fence waits that did wait (the GPU still on the segment) and
// the waits that asked for the flush bit (a flush of the open render pass on a tiler)
PT_REAL(glFlushMappedBufferRange);
void APIENTRY pt_glFlushMappedBufferRange(GLenum t, GLintptr o, GLsizeiptr n) {
	PT_Upload(PTU_FLUSHMAPPED, double(n) / 1e6);
	PT_CALL("glFlushMappedBufferRange", pt_real_glFlushMappedBufferRange(t, o, n));
}

PT_REAL(glFlushMappedBufferRangeEXT);
void APIENTRY pt_glFlushMappedBufferRangeEXT(GLenum t, GLintptr o, GLsizeiptr n) {
	PT_Upload(PTU_FLUSHMAPPED, double(n) / 1e6);
	PT_CALL("glFlushMappedBufferRangeEXT", pt_real_glFlushMappedBufferRangeEXT(t, o, n));
}

PT_REAL(glClientWaitSync);
GLenum APIENTRY pt_glClientWaitSync(GLsync s, GLbitfield f, GLuint64 timeout) {
	if(f & GL_SYNC_FLUSH_COMMANDS_BIT) {
		PT_Upload(PTU_FENCEFLUSHBIT, 0);
	}
	GLenum r;
	PT_CALL("glClientWaitSync", r = pt_real_glClientWaitSync(s, f, timeout));
	if(r == GL_CONDITION_SATISFIED || r == GL_TIMEOUT_EXPIRED) {
		PT_Upload(PTU_FENCEWAIT, 0);
	}
	return r;
}

PT_REAL(glCopyBufferSubData);
void APIENTRY pt_glCopyBufferSubData(GLenum r, GLenum w, GLintptr ro, GLintptr wo, GLsizeiptr n) {
	PT_Upload(PTU_COPYBUFFER, double(n) / 1e6);
	PT_CALL("glCopyBufferSubData", pt_real_glCopyBufferSubData(r, w, ro, wo, n));
}

PT_REAL(glTexImage2D);
void APIENTRY pt_glTexImage2D(GLenum t, GLint l, GLint i, GLsizei w, GLsizei h, GLint b, GLenum f, GLenum ty,
                              const void * p) {
	PT_Upload(PTU_TEXIMAGE, p ? PT_UploadMB(f, ty, w, h, 1) : 0);
	PT_CALL("glTexImage2D", pt_real_glTexImage2D(t, l, i, w, h, b, f, ty, p));
}

PT_REAL(glTexSubImage2D);
void APIENTRY pt_glTexSubImage2D(GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum ty,
                                 const void * p) {
	PT_Upload(PTU_TEXSUBIMAGE, PT_UploadMB(f, ty, w, h, 1));
	PT_CALL("glTexSubImage2D", pt_real_glTexSubImage2D(t, l, x, y, w, h, f, ty, p));
}

PT_REAL(glTexImage3D);
void APIENTRY pt_glTexImage3D(GLenum t, GLint l, GLint i, GLsizei w, GLsizei h, GLsizei d, GLint b, GLenum f, GLenum ty,
                              const void * p) {
	PT_Upload(PTU_TEXIMAGE, p ? PT_UploadMB(f, ty, w, h, d) : 0);
	PT_CALL("glTexImage3D", pt_real_glTexImage3D(t, l, i, w, h, d, b, f, ty, p));
}

PT_REAL(glTexSubImage3D);
void APIENTRY pt_glTexSubImage3D(GLenum t, GLint l, GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei d, GLenum f,
                                 GLenum ty, const void * p) {
	PT_Upload(PTU_TEXSUBIMAGE, PT_UploadMB(f, ty, w, h, d));
	PT_CALL("glTexSubImage3D", pt_real_glTexSubImage3D(t, l, x, y, z, w, h, d, f, ty, p));
}

PT_REAL(glCompressedTexImage2D);
void APIENTRY pt_glCompressedTexImage2D(GLenum t, GLint l, GLenum i, GLsizei w, GLsizei h, GLint b, GLsizei n,
                                        const void * p) {
	PT_Upload(PTU_COMPRESSED, p ? double(n) / 1e6 : 0);
	PT_CALL("glCompressedTexImage2D", pt_real_glCompressedTexImage2D(t, l, i, w, h, b, n, p));
}

PT_REAL(glCompressedTexSubImage2D);
void APIENTRY pt_glCompressedTexSubImage2D(GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f,
                                           GLsizei n, const void * p) {
	PT_Upload(PTU_COMPRESSED, double(n) / 1e6);
	PT_CALL("glCompressedTexSubImage2D", pt_real_glCompressedTexSubImage2D(t, l, x, y, w, h, f, n, p));
}

PT_REAL(glCompressedTexImage3D);
void APIENTRY pt_glCompressedTexImage3D(GLenum t, GLint l, GLenum i, GLsizei w, GLsizei h, GLsizei d, GLint b,
                                        GLsizei n, const void * p) {
	PT_Upload(PTU_COMPRESSED, p ? double(n) / 1e6 : 0);
	PT_CALL("glCompressedTexImage3D", pt_real_glCompressedTexImage3D(t, l, i, w, h, d, b, n, p));
}

PT_REAL(glCompressedTexSubImage3D);
void APIENTRY pt_glCompressedTexSubImage3D(GLenum t, GLint l, GLint x, GLint y, GLint z, GLsizei w, GLsizei h, GLsizei d,
                                           GLenum f, GLsizei n, const void * p) {
	PT_Upload(PTU_COMPRESSED, double(n) / 1e6);
	PT_CALL("glCompressedTexSubImage3D", pt_real_glCompressedTexSubImage3D(t, l, x, y, z, w, h, d, f, n, p));
}

PT_REAL(glTexStorage2D);
void APIENTRY pt_glTexStorage2D(GLenum t, GLsizei l, GLenum f, GLsizei w, GLsizei h) {
	PT_Upload(PTU_TEXSTORAGE, 0);
	PT_CALL("glTexStorage2D", pt_real_glTexStorage2D(t, l, f, w, h));
}

PT_REAL(glTexStorage3D);
void APIENTRY pt_glTexStorage3D(GLenum t, GLsizei l, GLenum f, GLsizei w, GLsizei h, GLsizei d) {
	PT_Upload(PTU_TEXSTORAGE, 0);
	PT_CALL("glTexStorage3D", pt_real_glTexStorage3D(t, l, f, w, h, d));
}

PT_REAL(glGenerateMipmap);
void APIENTRY pt_glGenerateMipmap(GLenum t) {
	PT_Upload(PTU_MIPMAP, 0);
	PT_CALL("glGenerateMipmap", pt_real_glGenerateMipmap(t));
}

// state the draws depend on: a change between two draws keeps a multi draw from merging them
// (glad's names are macros: pasted with ## here, a nested macro would expand them first)
#define PT_STATE_HOOK(name, params, args) \
	static decltype(glad_##name) pt_real_##name; \
	void APIENTRY pt_##name params { \
		ptDrawStateChanged = true; \
		PT_CALL(#name, pt_real_##name args); \
	}
PT_STATE_HOOK(glUseProgram, (GLuint p), (p))
PT_STATE_HOOK(glBindTexture, (GLenum t, GLuint x), (t, x))
PT_STATE_HOOK(glBlendFunc, (GLenum s, GLenum d), (s, d))
PT_STATE_HOOK(glBlendFuncSeparate, (GLenum a, GLenum b, GLenum c, GLenum d), (a, b, c, d))
PT_STATE_HOOK(glDepthFunc, (GLenum f), (f))
PT_STATE_HOOK(glCullFace, (GLenum f), (f))
PT_STATE_HOOK(glPolygonOffset, (GLfloat f, GLfloat u), (f, u))
PT_STATE_HOOK(glMinSampleShading, (GLfloat v), (v))
PT_STATE_HOOK(glTexParameteri, (GLenum t, GLenum n, GLint v), (t, n, v))
PT_STATE_HOOK(glTexParameterf, (GLenum t, GLenum n, GLfloat v), (t, n, v))
PT_STATE_HOOK(glUniform1f, (GLint l, GLfloat a), (l, a))
PT_STATE_HOOK(glUniform1i, (GLint l, GLint a), (l, a))
PT_STATE_HOOK(glUniform2f, (GLint l, GLfloat a, GLfloat b), (l, a, b))
PT_STATE_HOOK(glUniform3f, (GLint l, GLfloat a, GLfloat b, GLfloat c), (l, a, b, c))
PT_STATE_HOOK(glUniform4f, (GLint l, GLfloat a, GLfloat b, GLfloat c, GLfloat d), (l, a, b, c, d))
PT_STATE_HOOK(glUniform4fv, (GLint l, GLsizei n, const GLfloat * v), (l, n, v))
PT_STATE_HOOK(glUniformMatrix4fv, (GLint l, GLsizei n, GLboolean t, const GLfloat * v), (l, n, t, v))
PT_STATE_HOOK(glVertexAttribI4ui, (GLuint i, GLuint a, GLuint b, GLuint c, GLuint d), (i, a, b, c, d))
PT_STATE_HOOK(glVertexAttribPointer, (GLuint i, GLint s, GLenum t, GLboolean n, GLsizei st, const void * p),
              (i, s, t, n, st, p))
PT_STATE_HOOK(glBindVertexArray, (GLuint a), (a))
PT_STATE_HOOK(glBindVertexBuffer, (GLuint i, GLuint b, GLintptr o, GLsizei s), (i, b, o, s))
PT_STATE_HOOK(glBindBufferRange, (GLenum t, GLuint i, GLuint b, GLintptr o, GLsizeiptr s), (t, i, b, o, s))
PT_STATE_HOOK(glBindBufferBase, (GLenum t, GLuint i, GLuint b), (t, i, b))
#undef PT_STATE_HOOK

PT_REAL(glBindBuffer);
void APIENTRY pt_glBindBuffer(GLenum t, GLuint b) {
	if(t == GL_ELEMENT_ARRAY_BUFFER) {
		ptDrawStateChanged = true; // (the array buffer binding is not draw state with vertex attrib binding)
	}
	PT_CALL("glBindBuffer", pt_real_glBindBuffer(t, b));
}

// only ANGLE's counters around them (passtrace_angle): the draw and read buffer choices
PT_REAL(glDrawBuffers);
void APIENTRY pt_glDrawBuffers(GLsizei n, const GLenum * b) {
	PT_CALL("glDrawBuffers", pt_real_glDrawBuffers(n, b));
}

PT_REAL(glReadBuffer);
void APIENTRY pt_glReadBuffer(GLenum b) {
	PT_CALL("glReadBuffer", pt_real_glReadBuffer(b));
}

#undef PT_REAL

struct ptHook_t {
	void ** slot; // glad's pointer
	void ** real;
	void * hook;
};
std::vector<ptHook_t> ptHooks;

void PT_HookAll() {
	ptHooks.clear();
	#define PT_INSTALL(name) \
		if(glad_##name) { \
			pt_real_##name = glad_##name; \
			glad_##name = pt_##name; \
			ptHooks.push_back({ reinterpret_cast<void **>(&glad_##name), reinterpret_cast<void **>(&pt_real_##name), \
			                    reinterpret_cast<void *>(pt_##name) }); \
		}
	PT_INSTALL(glBindFramebuffer)
	PT_INSTALL(glViewport)
	PT_INSTALL(glScissor)
	PT_INSTALL(glEnable)
	PT_INSTALL(glDisable)
	PT_INSTALL(glDepthMask)
	PT_INSTALL(glColorMask)
	PT_INSTALL(glClear)
	PT_INSTALL(glClearBufferfv)
	PT_INSTALL(glClearBufferfi)
	PT_INSTALL(glInvalidateFramebuffer)
	PT_INSTALL(glDiscardFramebufferEXT)
	PT_INSTALL(glFramebufferTexture2D)
	PT_INSTALL(glFramebufferTextureLayer)
	PT_INSTALL(glFramebufferRenderbuffer)
	PT_INSTALL(glFramebufferTexture2DMultisampleEXT)
	PT_INSTALL(glDeleteFramebuffers)
	PT_INSTALL(glRenderbufferStorage)
	PT_INSTALL(glRenderbufferStorageMultisample)
	PT_INSTALL(glRenderbufferStorageMultisampleANGLE)
	PT_INSTALL(glRenderbufferStorageMultisampleEXT)
	PT_INSTALL(glDeleteRenderbuffers)
	PT_INSTALL(glBlitFramebuffer)
	PT_INSTALL(glBlitFramebufferANGLE)
	PT_INSTALL(glCopyTexSubImage2D)
	PT_INSTALL(glCopyTexImage2D)
	PT_INSTALL(glCopyImageSubData)
	PT_INSTALL(glFlush)
	PT_INSTALL(glFinish)
	PT_INSTALL(glReadPixels)
	PT_INSTALL(glDrawArrays)
	PT_INSTALL(glDrawElements)
	PT_INSTALL(glDrawRangeElements)
	PT_INSTALL(glDrawArraysInstanced)
	PT_INSTALL(glDrawElementsInstanced)
	PT_INSTALL(glDrawElementsBaseVertex)
	PT_INSTALL(glDrawRangeElementsBaseVertex)
	PT_INSTALL(glDrawElementsInstancedBaseVertex)
	PT_INSTALL(glDrawElementsBaseVertexEXT)
	PT_INSTALL(glDrawRangeElementsBaseVertexEXT)
	PT_INSTALL(glDrawElementsBaseVertexOES)
	PT_INSTALL(glDrawRangeElementsBaseVertexOES)
	PT_INSTALL(glDrawElementsInstancedBaseVertexBaseInstanceEXT)
	PT_INSTALL(glDrawArraysInstancedBaseInstanceEXT)
	PT_INSTALL(glDrawElementsInstancedBaseInstanceEXT)
	PT_INSTALL(glDrawArraysIndirect)
	PT_INSTALL(glDrawElementsIndirect)
	PT_INSTALL(glMultiDrawElementsIndirectEXT)
	PT_INSTALL(glMultiDrawArraysIndirectEXT)
	PT_INSTALL(glMultiDrawElementsBaseVertexEXT)
	PT_INSTALL(glMultiDrawElementsEXT)
	PT_INSTALL(glMultiDrawArraysEXT)
	PT_INSTALL(glBufferData)
	PT_INSTALL(glBufferSubData)
	PT_INSTALL(glBufferStorageEXT)
	PT_INSTALL(glMapBufferRange)
	PT_INSTALL(glMapBufferRangeEXT)
	PT_INSTALL(glMapBufferOES)
	PT_INSTALL(glUnmapBuffer)
	PT_INSTALL(glUnmapBufferOES)
	PT_INSTALL(glFlushMappedBufferRange)
	PT_INSTALL(glFlushMappedBufferRangeEXT)
	PT_INSTALL(glClientWaitSync)
	PT_INSTALL(glCopyBufferSubData)
	PT_INSTALL(glTexImage2D)
	PT_INSTALL(glTexSubImage2D)
	PT_INSTALL(glTexImage3D)
	PT_INSTALL(glTexSubImage3D)
	PT_INSTALL(glCompressedTexImage2D)
	PT_INSTALL(glCompressedTexSubImage2D)
	PT_INSTALL(glCompressedTexImage3D)
	PT_INSTALL(glCompressedTexSubImage3D)
	PT_INSTALL(glTexStorage2D)
	PT_INSTALL(glTexStorage3D)
	PT_INSTALL(glGenerateMipmap)
	PT_INSTALL(glUseProgram)
	PT_INSTALL(glBindTexture)
	PT_INSTALL(glBlendFunc)
	PT_INSTALL(glBlendFuncSeparate)
	PT_INSTALL(glDepthFunc)
	PT_INSTALL(glCullFace)
	PT_INSTALL(glPolygonOffset)
	PT_INSTALL(glMinSampleShading)
	PT_INSTALL(glTexParameteri)
	PT_INSTALL(glTexParameterf)
	PT_INSTALL(glUniform1f)
	PT_INSTALL(glUniform1i)
	PT_INSTALL(glUniform2f)
	PT_INSTALL(glUniform3f)
	PT_INSTALL(glUniform4f)
	PT_INSTALL(glUniform4fv)
	PT_INSTALL(glUniformMatrix4fv)
	PT_INSTALL(glVertexAttribI4ui)
	PT_INSTALL(glVertexAttribPointer)
	PT_INSTALL(glBindVertexArray)
	PT_INSTALL(glBindVertexBuffer)
	PT_INSTALL(glBindBufferRange)
	PT_INSTALL(glBindBufferBase)
	PT_INSTALL(glBindBuffer)
	if(ptAngleCalls) {
		PT_INSTALL(glDrawBuffers)
		PT_INSTALL(glReadBuffer)
	}
	#undef PT_INSTALL
}

void PT_UnhookAll() {
	for(ptHook_t & h : ptHooks) {
		if(*h.slot == h.hook) {
			*h.slot = *h.real;
		}
	}
	ptHooks.clear();
}

// the hooks are still glad's pointers (a new context reloads them)
bool PT_HooksInPlace() {
	return !ptHooks.empty() && *ptHooks.front().slot == ptHooks.front().hook;
}

void PT_ResetFrame() {
	ptFrameText.clear();
	ptFramePasses = ptFrameLoads = ptFrameColorLoads = ptFrameDepthLoads = 0;
	ptFrameLoadMB = ptFrameStoreMB = ptFrameCopyMB = 0;
	ptFrameDraws = ptFrameMultiDraws = ptFrameMultiDrawParts = 0;
	ptFrameSameStateDraws = 0;
	ptDrawStateChanged = true;
	ptFrameAnglePasses = 0;
	for(int k = 0; k < PTU_NUM; k++) {
		ptFrameUploads[k] = 0;
		ptFrameUploadMB[k] = 0;
	}
	// the window keeps nothing from the frame before
	ptFrameBuffer_t & win = PT_Lookup(0);
	win.att[PT_C0].invalid = win.att[PT_DS].invalid = true;
}

// a listing line by line
void PT_PrintListing(const std::string & header, const std::string & text) {
	LogInfo << header;
	size_t start = 0;
	while(start < text.size()) {
		size_t end = text.find('\n', start);
		if(end == std::string::npos) {
			end = text.size();
		}
		LogInfo << text.substr(start, end - start);
		start = end + 1;
	}
}

void PT_Report() {
	const ptWindow_t & w = ptWin;
	std::string line = format("Render passes (passtrace, %d frames): %d..%d passes a frame, %d..%d LOAD a frame (color %d, "
	                          "depth/stencil %d at most), %.1f MB loaded, %.1f MB stored, %.1f MB copied a frame (the "
	                          "attachments' formats)", w.frames, w.minPasses, w.maxPasses, w.minLoads, w.maxLoads,
	                          w.maxColorLoads, w.maxDepthLoads, w.loadMB / w.frames, w.storeMB / w.frames,
	                          w.copyMB / w.frames);
	line += format("; draw calls a frame %.1f (most %d), %.1f right after a draw with the same state, multi draws %.1f "
	               "with %.1f draws in them", double(w.draws) / w.frames, w.maxDraws, double(w.sameStateDraws) / w.frames,
	               double(w.multiDraws) / w.frames, double(w.multiDrawParts) / w.frames);
	if(ptAngle) {
		line += " | ANGLE a frame (mean, highest):";
		bool first = true;
		for(ptAngleCounter_t & c : ptAngleCounters) {
			if(c.index < 0) {
				continue;
			}
			line += format("%s %s %.1f %llu", first ? "" : ",", c.name, double(c.sum) / w.frames, (unsigned long long)c.max);
			first = false;
			c.sum = c.max = 0;
		}
	}
	LogInfo << line;
	line = "Uploads a frame (passtrace; mean calls, MB, most calls):";
	bool first = true;
	for(int k = 0; k < PTU_NUM; k++) {
		if(!w.uploads[k]) {
			continue;
		}
		line += format("%s %s %.1f %.3f MB (%d)", first ? "" : ",", ptUploadName[k], double(w.uploads[k]) / w.frames,
		               w.uploadMB[k] / w.frames, w.maxUploads[k]);
		first = false;
	}
	if(first) {
		line += " none";
	}
	LogInfo << line;
	if(!ptSites.empty()) {
		// the busiest call sites, most calls first
		std::sort(ptSites.begin(), ptSites.end(), [](const ptSite_t & a, const ptSite_t & b) { return a.calls > b.calls; });
		line = "Upload sites (calls, MB a frame; module+offset):";
		for(size_t i = 0; i < ptSites.size() && i < 12; i++) {
			const ptSite_t & s = ptSites[i];
			const char * module = "?";
			unsigned long offset = (unsigned long)(uintptr_t)s.site;
			Dl_info info;
			if(s.site && dladdr(s.site, &info) && info.dli_fname) {
				const char * slash = std::strrchr(info.dli_fname, '/');
				module = slash ? slash + 1 : info.dli_fname;
				offset = (unsigned long)(static_cast<const char *>(s.site) - static_cast<const char *>(info.dli_fbase));
			}
			line += format("%s %s %s+0x%lx %.1f %.3f", i ? "," : "", ptUploadName[s.kind], module, offset,
			               double(s.calls) / w.frames, s.mb / w.frames);
		}
		LogInfo << line;
	}
	ptSites.clear();
	if(w.maxLoads > 0) {
		PT_PrintListing("the passes of the frame with the most LOADs:", w.worstText);
	} else if(w.maxPasses != w.minPasses && !ptAngleCalls) {
		// what the frames with a pass more than the others draw
		PT_PrintListing(format("the passes of the frame with the most passes (%d, others %d):", w.maxPasses, w.minPasses),
		                w.mostText);
	} else if(w.maxPasses != ptLastReportedPasses || ptAngleCalls) {
		PT_PrintListing("the passes of a frame:", w.lastText);
	}
	ptLastReportedPasses = w.maxPasses;
}

void PT_Begin() {
	ptThread = pthread_self();
	ptFrameBuffers.clear();
	ptPass = ptPass_t();
	GLint fb = 0;
	glad_glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &fb);
	ptDrawFB = ptReadFB = GLuint(fb);
	ptViewportW = ptViewportH = 0;
	ptScissorOn = false;
	ptDepthMask = ptColorMask = true;
	ptWin = ptWindow_t();
	ptLastReportedPasses = -1;
	ptSites.clear();
	PT_InitAngle();
	ptAngleCalls = ptAngle && g_traceAngle;
	PT_ResetFrame();
	PT_HookAll();
	ptInstalled = true;
	LogInfo << "passtrace " << g_traceFrames << ": the render passes and uploads of every frame, a report every "
	        << g_traceFrames << " frames" << (ptAngle ? " (with ANGLE's counters)" : "")
	        << (ptAngleCalls ? ", ANGLE's counters around every call" : "");
}

void PT_Stop() {
	PT_UnhookAll();
	ptInstalled = false;
}

} // anonymous namespace

void contextReady() {
	readSettings();
	// the old context's hooks and counters are gone with it
	ptInstalled = false;
	ptHooks.clear();
	ptRenderbufferSamples.clear();
	ptPerfLoaded = ptPerfOk = ptMonitorOn = false;
	ptAngle = false;
	ptAllSetup = false;
	if(g_traceFrames > 0) {
		PT_Begin();
	}
}

void endFrame() {
	readSettings();
	if(ptInstalled && !PT_HooksInPlace()) {
		// glad reloaded the entry points (a new context without contextReady): begin again
		ptInstalled = false;
		ptHooks.clear();
	}
	if(ptInstalled) {
		PT_EndPass("swap");
		if(ptAngleCalls) {
			PT_AngleCall("the swap", false);
			ptFrameText += format("  ANGLE began %lld render passes in this frame's calls, the trace %d\n",
			                      ptFrameAnglePasses, ptFramePasses);
		}
		if(ptAngle && PT_PerfRead(0)) {
			PT_ReadAngle();
		}
		ptWindow_t & w = ptWin;
		if(w.frames == 0) {
			w.minPasses = w.maxPasses = ptFramePasses;
			w.minLoads = w.maxLoads = ptFrameLoads;
		}
		w.frames++;
		w.minPasses = std::min(w.minPasses, ptFramePasses);
		w.maxPasses = std::max(w.maxPasses, ptFramePasses);
		w.minLoads = std::min(w.minLoads, ptFrameLoads);
		w.maxLoads = std::max(w.maxLoads, ptFrameLoads);
		w.maxColorLoads = std::max(w.maxColorLoads, ptFrameColorLoads);
		w.maxDepthLoads = std::max(w.maxDepthLoads, ptFrameDepthLoads);
		w.loadMB += ptFrameLoadMB;
		w.storeMB += ptFrameStoreMB;
		w.copyMB += ptFrameCopyMB;
		w.draws += ptFrameDraws;
		w.maxDraws = std::max(w.maxDraws, ptFrameDraws);
		w.multiDraws += ptFrameMultiDraws;
		w.multiDrawParts += ptFrameMultiDrawParts;
		w.sameStateDraws += ptFrameSameStateDraws;
		for(int k = 0; k < PTU_NUM; k++) {
			w.uploads[k] += ptFrameUploads[k];
			w.uploadMB[k] += ptFrameUploadMB[k];
			w.maxUploads[k] = std::max(w.maxUploads[k], ptFrameUploads[k]);
		}
		if(ptFrameLoads > w.worstLoads) {
			w.worstLoads = ptFrameLoads;
			w.worstText = ptFrameText;
		}
		w.lastText = ptFrameText;
		if(ptFramePasses > w.mostPasses) {
			w.mostPasses = ptFramePasses;
			w.mostText = ptFrameText;
		}
		if(w.frames >= g_traceFrames) {
			PT_Report();
			w = ptWindow_t();
		}
		PT_ResetFrame();
	}
	const bool wanted = g_traceFrames > 0;
	if(ptInstalled && wanted && ptAngle && g_traceAngle != ptAngleCalls) {
		// the extra hooks go in or out with it
		PT_Stop();
	}
	if(wanted != ptInstalled) {
		if(wanted) {
			PT_Begin();
		} else {
			PT_Stop();
		}
	}
	// anglecounters: all of ANGLE's counters, read at the frame's end before the swap
	if(g_angleCounters > 0) {
		if(!ptAllSetup) {
			PT_InitAllCounters();
		}
		if(!ptAllCounters.empty() && PT_PerfRead(0)) {
			PT_AllCounters();
		}
	} else if(ptAllSetup) {
		ptAllSetup = false;
		ptAllCounters.clear();
	}
}

bool consoleCommand(std::string_view text) {
	readSettings();
	while(!text.empty() && text.front() == ' ') {
		text.remove_prefix(1);
	}
	const size_t space = text.find(' ');
	const std::string_view name = text.substr(0, space);
	std::string value(space == std::string_view::npos ? std::string_view() : text.substr(space + 1));
	const int number = value.empty() ? -1 : std::atoi(value.c_str());
	if(name == "passtrace") {
		if(number >= 0) {
			g_traceFrames = number;
		}
		LogInfo << "passtrace " << g_traceFrames << " (a report every N frames, 0 off)";
		return true;
	}
	if(name == "passtrace_angle") {
		if(number >= 0) {
			g_traceAngle = number != 0;
		}
		LogInfo << "passtrace_angle " << (g_traceAngle ? 1 : 0) << " (ANGLE's counters around every traced call)";
		return true;
	}
	if(name == "anglecounters") {
		if(number >= 0) {
			g_angleCounters = number;
		}
		LogInfo << "anglecounters " << g_angleCounters << " (all of ANGLE's counters every N frames, 0 off)";
		return true;
	}
	return false;
}

} // namespace gl_passtrace

#else // ANDROID

namespace gl_passtrace {

void contextReady() { }

void endFrame() { }

bool consoleCommand(std::string_view text) {
	(void)text;
	return false;
}

} // namespace gl_passtrace

#endif // ANDROID
