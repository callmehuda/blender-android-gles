/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup gpu
 *
 * OpenGL ES 3.2 compatibility helpers for the OpenGL backend.
 *
 * The OpenGL backend targets desktop OpenGL 4.3+ and relies on a handful of
 * entry points that do not exist in OpenGL ES 3.2. This header centralizes the
 * adapters needed to run that backend on top of an OpenGL ES 3.2 implementation
 * (Android, via EGL). On desktop builds the helpers forward to the native
 * entry points, so call sites stay identical for both profiles.
 *
 * Features without an ES equivalent (texture views, shader draw parameters,
 * multi-bind, texture barriers, derivative control) are reported as
 * unsupported through the GPU capabilities instead of being emulated.
 */

#pragma once

#  include <epoxy/gl.h>

#  include <cstring>

namespace blender::gpu::gles {

/**
 * OpenGL ES 3.2 has no `glClipControl()`. `EXT_clip_control` provides the same
 * control when the driver exposes it. Without it the ES default clip volume is
 * kept (lower-left origin, zero-to-one depth), which is what Blender selects by
 * default.
 */
inline void clip_control(const bool zero_to_one)
{
#ifdef WITH_OPENGL_ES
  if (epoxy_has_gl_extension("GL_EXT_clip_control")) {
    glClipControlEXT(GL_LOWER_LEFT, zero_to_one ? GL_ZERO_TO_ONE_EXT : GL_NEGATIVE_ONE_TO_ONE_EXT);
  }
#else
  if (zero_to_one) {
    glClipControl(GL_LOWER_LEFT, GL_ZERO_TO_ONE);
  }
  else {
    glClipControl(GL_LOWER_LEFT, GL_NEGATIVE_ONE_TO_ONE);
  }
#endif
}

/** OpenGL ES has no singular `glDrawBuffer()`; `glDrawBuffers()` covers it. */
inline void draw_buffer(const GLenum mode)
{
#ifdef WITH_OPENGL_ES
  glDrawBuffers(1, &mode);
#else
  glDrawBuffer(mode);
#endif
}

/**
 * OpenGL ES always uses the last vertex as the provoking vertex, which is also
 * Blender's default (`GPU_VERTEX_LAST`). `GPU_VERTEX_FIRST` has no ES
 * equivalent and is ignored.
 */
inline void provoking_vertex(const bool first_vertex)
{
#ifdef WITH_OPENGL_ES
  (void)first_vertex;
  /* Last-vertex convention is the only one available on OpenGL ES. */
#else
  glProvokingVertex(first_vertex ? GL_FIRST_VERTEX_CONVENTION : GL_LAST_VERTEX_CONVENTION);
#endif
}

/**
 * OpenGL ES 3.2 has no `glClearBufferData()`. Both call sites clear a 32-bit
 * pattern, so a mapped write produces the same result. The desktop path keeps
 * the native call.
 */
inline void clear_buffer_data(const GLenum target, const GLsizeiptr size, const uint32_t value)
{
#ifdef WITH_OPENGL_ES
  void *ptr = glMapBufferRange(target, 0, size, GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT);
  if (ptr != nullptr) {
    size_t offset = 0;
    while (offset + sizeof(uint32_t) <= size_t(size)) {
      memcpy(static_cast<uint8_t *>(ptr) + offset, &value, sizeof(uint32_t));
      offset += sizeof(uint32_t);
    }
    if (offset < size_t(size)) {
      memcpy(static_cast<uint8_t *>(ptr) + offset, &value, size_t(size) - offset);
    }
    glUnmapBuffer(target);
  }
#else
  glClearBufferData(target, GL_R32UI, GL_RED_INTEGER, GL_UNSIGNED_INT, &value);
#endif
}

/** OpenGL ES 3.2 has no `glGetBufferSubData()`; map and copy instead. */
inline void get_buffer_sub_data(const GLenum target,
                                const GLintptr offset,
                                const GLsizeiptr size,
                                void *data)
{
#ifdef WITH_OPENGL_ES
  void *ptr = glMapBufferRange(target, offset, size, GL_MAP_READ_BIT);
  if (ptr != nullptr) {
    memcpy(data, ptr, size_t(size));
    glUnmapBuffer(target);
  }
#else
  glGetBufferSubData(target, offset, size, data);
#endif
}

/** OpenGL ES 3.2 has no `glMapBuffer()`; use `glMapBufferRange()`. */
inline void *map_buffer_read(const GLenum target, const GLsizeiptr size)
{
#ifdef WITH_OPENGL_ES
  return glMapBufferRange(target, 0, size, GL_MAP_READ_BIT);
#else
  return glMapBuffer(target, GL_READ_ONLY);
#endif
}

inline void *map_buffer_write(const GLenum target, const GLsizeiptr size)
{
#ifdef WITH_OPENGL_ES
  return glMapBufferRange(target, 0, size, GL_MAP_WRITE_BIT);
#else
  return glMapBuffer(target, GL_WRITE_ONLY);
#endif
}

}  // namespace blender::gpu::gles
