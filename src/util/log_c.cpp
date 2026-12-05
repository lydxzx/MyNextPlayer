// mnp_log_emit_c 的实现：把 C 编译单元的日志调用转进 jishi::log，
// 让 .c 渲染文件与 C++ 走同一条管线（级别门控/环形缓冲/落盘/错误自动 dump）。
// 为什么走 emitText 而不是 emit：body 已在本函数完成一次 vsnprintf，
// 再经 emit 会做第二次格式化；emitText 直接收成品字符串。
#include "util/log.h"

#include <cstdarg>
#include <string>

extern "C" void mnp_log_emit_c(int level, int sink, const char* tag,
                               const char* fmt, ...) {
    if (level < 0 || level > 3 || !tag || !fmt) return;
    va_list ap;
    va_start(ap, fmt);
    va_list ap2;
    va_copy(ap2, ap);
    const int n = std::vsnprintf(nullptr, 0, fmt, ap);
    va_end(ap);
    if (n < 0) {
        va_end(ap2);
        return;
    }
    std::string body(static_cast<size_t>(n), '\0');
    std::vsnprintf(body.data(), body.size() + 1, fmt, ap2);
    va_end(ap2);
    jishi::log::emitText(static_cast<jishi::log::Level>(level),
                         sink == 0 ? jishi::log::Sink::Out : jishi::log::Sink::Err,
                         tag, std::move(body));
}
