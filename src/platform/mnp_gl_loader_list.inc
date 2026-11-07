/* =====================================================================
 * 【蓝图 K 项·阶段③】Windows GL 加载器函数集（X 宏表）
 *
 * 覆盖 gl_renderer.c / mnp_render.cpp 实际调用的全部 GL ≥1.2 函数
 * （opengl32.dll 仅导出 GL 1.1）。GL 1.1 函数（glBindTexture/glClear/
 * glDrawArrays 等 17 个）直接走 gl.h + opengl32.dll，不在此表。
 *
 * 项格式：MNP_GL_FN(返回类型, 函数名, 参数表, 实参表)
 *   - 头文件用 (ret, name, params) 生成原型
 *   - 桩实现用 (ret, name, params, args) 生成转发体
 * 漂移防护：bench/verify_gl_loader.sh 在 Linux 侧校验"消费方调用集 ⊆
 * 本表 ∪ GL1.1 白名单"——新增 GL 调用必须同步入表。
 * ===================================================================== */
#ifndef MNP_GL_FN
#error "mnp_gl_loader_list.inc 必须在定义 MNP_GL_FN 后包含"
#endif

/* ---- 着色器/程序（GL 2.0）---- */
MNP_GL_FN(void,   glAttachShader,         (GLuint program, GLuint shader), (program, shader))
MNP_GL_FN(void,   glCompileShader,        (GLuint shader), (shader))
MNP_GL_FN(GLuint, glCreateProgram,        (void), ())
MNP_GL_FN(GLuint, glCreateShader,         (GLenum type), (type))
MNP_GL_FN(void,   glDeleteProgram,        (GLuint program), (program))
MNP_GL_FN(void,   glDeleteShader,         (GLuint shader), (shader))
MNP_GL_FN(void,   glGetProgramInfoLog,    (GLuint program, GLsizei bufSize, GLsizei* length, char* infoLog), (program, bufSize, length, infoLog))
MNP_GL_FN(void,   glGetProgramiv,         (GLuint program, GLenum pname, GLint* params), (program, pname, params))
MNP_GL_FN(void,   glGetShaderInfoLog,     (GLuint shader, GLsizei bufSize, GLsizei* length, char* infoLog), (shader, bufSize, length, infoLog))
MNP_GL_FN(void,   glGetShaderiv,          (GLuint shader, GLenum pname, GLint* params), (shader, pname, params))
/* 【修改88 补漏】interop 探针（gl_interop_setup_planes）用它校验映射出来的
   平面尺寸/位深。此前只靠头文件里的隐式声明链接，未入本表 →
   bench/verify_gl_loader.sh 一直报"未入加载器转发表"。按本表纪律补齐。 */
MNP_GL_FN(void,   glGetTexLevelParameteriv, (GLenum target, GLint level, GLenum pname, GLint* params), (target, level, pname, params))
/* 【S3-c】3.3 Core 上下文里 glGetString(GL_EXTENSIONS) 恒为 NULL（已废弃查询），
   探测 GL_KHR_parallel_shader_compile 只能走 glGetStringi（GL 3.0+ 必有） */
MNP_GL_FN(const GLubyte*, glGetStringi,   (GLenum pname, GLuint index), (pname, index))
MNP_GL_FN(GLint,  glGetUniformLocation,   (GLuint program, const char* name), (program, name))
MNP_GL_FN(void,   glLinkProgram,          (GLuint program), (program))
/* 【#48-B】program 二进制磁盘缓存的两个入口点（GL_ARB_get_program_binary）。
   本机能力实测：ARB_get_program_binary=1、formats=1（gl_renderer.c init 期打这一行）。
   解析失败时按本表既有纪律"告警一次 + 空操作"，缓存路径另有长度/格式校验兜底，
   不会把空操作当成缓存命中。 */
MNP_GL_FN(void,   glGetProgramBinary,     (GLuint program, GLsizei bufSize, GLsizei* length, GLenum* binaryFormat, void* binary), (program, bufSize, length, binaryFormat, binary))
MNP_GL_FN(void,   glProgramBinary,        (GLuint program, GLenum binaryFormat, const void* binary, GLsizei length), (program, binaryFormat, binary, length))
/* 【#48-B】缓存命中后的最后一道校验：glValidateProgram + GL_VALIDATE_STATUS。
   不在表里时 Windows 侧会退化成"隐式声明 + 链接失败/空操作"，校验就形同虚设。 */
MNP_GL_FN(void,   glValidateProgram,      (GLuint program), (program))
MNP_GL_FN(void,   glShaderSource,         (GLuint shader, GLsizei count, const char* const* string, const GLint* length), (shader, count, string, length))
MNP_GL_FN(void,   glUseProgram,           (GLuint program), (program))

/* ---- uniform ---- */
MNP_GL_FN(void, glUniform1f,        (GLint location, GLfloat v0), (location, v0))
MNP_GL_FN(void, glUniform1i,        (GLint location, GLint v0), (location, v0))
MNP_GL_FN(void, glUniform2f,        (GLint location, GLfloat v0, GLfloat v1), (location, v0, v1))
MNP_GL_FN(void, glUniform4f,        (GLint location, GLfloat v0, GLfloat v1, GLfloat v2, GLfloat v3), (location, v0, v1, v2, v3))
MNP_GL_FN(void, glUniformMatrix3fv, (GLint location, GLsizei count, GLboolean transpose, const GLfloat* value), (location, count, transpose, value))

/* ---- VAO/VBO（GL 3.0/1.5）---- */
MNP_GL_FN(void,       glBindBuffer,            (GLenum target, GLuint buffer), (target, buffer))
MNP_GL_FN(void,       glBindVertexArray,       (GLuint array), (array))
MNP_GL_FN(void,       glBufferData,            (GLenum target, GLsizeiptr size, const void* data, GLenum usage), (target, size, data, usage))
MNP_GL_FN(void,       glBufferSubData,         (GLenum target, GLintptr offset, GLsizeiptr size, const void* data), (target, offset, size, data))
MNP_GL_FN(void,       glDeleteBuffers,         (GLsizei n, const GLuint* buffers), (n, buffers))
MNP_GL_FN(void,       glDeleteVertexArrays,    (GLsizei n, const GLuint* arrays), (n, arrays))
MNP_GL_FN(void,       glEnableVertexAttribArray, (GLuint index), (index))
MNP_GL_FN(void,       glGenBuffers,            (GLsizei n, GLuint* buffers), (n, buffers))
MNP_GL_FN(void,       glGenVertexArrays,       (GLsizei n, GLuint* arrays), (n, arrays))
MNP_GL_FN(void*,      glMapBufferRange,        (GLenum target, GLintptr offset, GLsizeiptr length, GLbitfield access), (target, offset, length, access))
MNP_GL_FN(void,       glVertexAttribPointer,   (GLuint index, GLint size, GLenum type, GLboolean normalized, GLsizei stride, const void* pointer), (index, size, type, normalized, stride, pointer))
MNP_GL_FN(GLboolean,  glUnmapBuffer,           (GLenum target), (target))

/* ---- FBO（GL 3.0）---- */
MNP_GL_FN(void,   glBindFramebuffer,       (GLenum target, GLuint framebuffer), (target, framebuffer))
MNP_GL_FN(GLenum, glCheckFramebufferStatus, (GLenum target), (target))
MNP_GL_FN(void,   glDeleteFramebuffers,    (GLsizei n, const GLuint* framebuffers), (n, framebuffers))
MNP_GL_FN(void,   glFramebufferTexture2D,  (GLenum target, GLenum attachment, GLenum textarget, GLuint texture, GLint level), (target, attachment, textarget, texture, level))
MNP_GL_FN(void,   glGenFramebuffers,       (GLsizei n, GLuint* framebuffers), (n, framebuffers))

/* ---- sync（GL 3.2）/ 纹理单元（GL 1.3）---- */
MNP_GL_FN(GLenum,  glClientWaitSync, (GLsync sync, GLbitfield flags, unsigned long long timeout), (sync, flags, timeout))
MNP_GL_FN(void,    glDeleteSync,     (GLsync sync), (sync))
MNP_GL_FN(GLsync,  glFenceSync,      (GLenum condition, GLbitfield flags), (condition, flags))
MNP_GL_FN(void,    glActiveTexture,  (GLenum texture), (texture))

/* ---- 计时查询（GL 3.3 / GL_ARB_timer_query）----
 * R2 用它量"**能被 render_scale 缩掉的那一段**"的 GPU 实际耗时（视频 pass），
 * 而不是整圈（整圈里 present/VSync 占大头，降分辨率碰不到）。
 * 解析失败时桩会空操作；gl_renderer.c 侧另有 GL_ARB_timer_query 能力门控。 */
MNP_GL_FN(void, glGenQueries,          (GLsizei n, GLuint* ids), (n, ids))
MNP_GL_FN(void, glDeleteQueries,       (GLsizei n, const GLuint* ids), (n, ids))
MNP_GL_FN(void, glBeginQuery,          (GLenum target, GLuint id), (target, id))
MNP_GL_FN(void, glEndQuery,            (GLenum target), (target))
MNP_GL_FN(void, glGetQueryObjectuiv,   (GLuint id, GLenum pname, GLuint* params), (id, pname, params))
MNP_GL_FN(void, glGetQueryObjectui64v, (GLuint id, GLenum pname, unsigned long long* params), (id, pname, params))
