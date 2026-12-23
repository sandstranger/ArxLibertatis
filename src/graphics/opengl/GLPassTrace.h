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

#ifndef ARX_GRAPHICS_OPENGL_GLPASSTRACE_H
#define ARX_GRAPHICS_OPENGL_GLPASSTRACE_H

#include <string_view>

/*
 * passtrace N (Android, OpenGL ES): the render passes a tile based GPU runs for a frame's GL calls, on the phone
 * and with any driver, and the uploads of the frame.
 *
 * While it is on, glad's entry points are the tracer's, which counts what each pass loads into the tiles and
 * stores from them: a pass begins with the first draw or clear after a framebuffer is bound; an attachment its
 * framebuffer does not clear (whole, before any draw) and that was not invalidated since its last pass is loaded;
 * the pass ends at the next bind of another framebuffer, a blit, a copy, a read back, a flush or the swap. That is
 * what a tiler's driver has to do for those calls (the counting of the other engines' tracers and the desktop
 * stands'); a driver may do worse, never better. The bytes a pixel are each attachment's own (its format; a
 * multisampled renderbuffer's samples when they are real storage, not EXT_multisampled_render_to_texture's). It
 * also counts the uploads (buffer data, sub data, maps, unmaps, explicit flushes, fence waits that waited and the
 * waits with the flush bit, buffer copies, texture images, storage, mipmaps: calls and MB, with their call sites)
 * and the draw calls. Under ANGLE the report also has ANGLE's own counters of the frame (GL_AMD_performance_monitor:
 * its render passes, attachment loads and stores, unresolves of its emulated multisampled render-to-texture).
 *
 * Every N frames lines in the log: the passes and loads of a frame (lowest..highest over the N frames), the MB
 * loaded, stored and copied, the draw calls, a line of the uploads and one of their busiest call sites, then the
 * passes of the frame with the most loads when there were any, else of the frame with the most passes when the
 * frames differ, or of a frame when its passes changed since the last report. 0: glad's pointers are the renderer's
 * own again, nothing is counted. GL calls of other threads pass through.
 *
 * passtrace_angle 1 (ANGLE): its counters are read around every traced call, and the listing of a frame, given at
 * every report, says where ANGLE began a render pass or loaded an attachment ("in" the call, or "before" it: in a
 * call not traced since the last one). Slow.
 *
 * anglecounters N (ANGLE): every N frames each of ANGLE's counters, its mean a frame over the N frames and its
 * value now. Without passtrace too.
 *
 * The settings: the environment (ARX_PASSTRACE, ARX_PASSTRACE_ANGLE, ARX_ANGLECOUNTERS) at the start, then the
 * script console ("passtrace 300", "passtrace_angle 1", "anglecounters 300", typed as they are).
 */

namespace gl_passtrace {

//! A new context, its entry points just loaded by glad: the hooks of a trace that is on go in at once (the context's
//! first framebuffers and renderbuffers are made before its first frame).
void contextReady();

//! Right before each swap: the frame's last pass ends, every N frames the report; the hooks go in and out with the
//! settings between frames.
void endFrame();

//! The console's "passtrace N", "passtrace_angle 0|1" and "anglecounters N": true when the text was one of them
//! (then it is no script).
bool consoleCommand(std::string_view text);

} // namespace gl_passtrace

#endif // ARX_GRAPHICS_OPENGL_GLPASSTRACE_H
