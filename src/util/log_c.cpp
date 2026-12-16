// mnp_log_emit_c 的实现：把 C 编译单元的日志调用转进 jishi::log，
// 让 .c 渲染文件与 C++ 走同一条管线（级别门控/环形缓冲/落盘/错误自动 dump）。
// 格式化统一走 emitV：栈缓冲优先，只有超长才分配堆；终止符容量按 n+1 留出
// （旧实现自己写了一份"先量长度再分配"的版本，且越界写了 1 字节终止符）。
#include "util/log.h"

#include <cstdarg>

extern "C" void mnp_log_emit_c(int level, int sink, const char* tag,
                               const char* fmt, ...) {
    if (level < 0 || level > 3 || sink < 0 || sink > 1 || !tag || !fmt) return;
    va_list ap;
    va_start(ap, fmt);
    jishi::log::emitV(static_cast<jishi::log::Level>(level),
                      sink == 0 ? jishi::log::Sink::Out : jishi::log::Sink::Err,
                      tag, fmt, ap);
    va_end(ap);
}
