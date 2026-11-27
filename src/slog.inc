/* SPDX-License-Identifier: MIT
 * Events for the QNX system log (slogger2), read with slog2info.
 *
 * libslog2 is loaded at run time instead of being linked. A filesystem ported
 * from Linux links -lfuse3 and nothing else; adding a library to that line
 * would mean changing every such project's build. Without libslog2 or
 * slogger2 on the target, logging is simply off.
 */
#include <sys/slog2.h>
#include <dlfcn.h>
#include <stdarg.h>
static slog2_buffer_t qf_log_buffer;
static int (*qf_log_write)(slog2_buffer_t, _Uint16t, _Uint8t, const char *, va_list);
static void qf_log_open(const char *name)
{
    if (qf_log_buffer)
        return;
    void *library = dlopen("libslog2.so.1", RTLD_NOW | RTLD_GLOBAL);
    if (!library)
        return;
    int (*enroll)(const slog2_buffer_set_config_t *, slog2_buffer_t *, _Uint32t) =
        (int (*)(const slog2_buffer_set_config_t *, slog2_buffer_t *, _Uint32t))dlsym(
            library, "slog2_register");
    qf_log_write = (int (*)(slog2_buffer_t, _Uint16t, _Uint8t, const char *, va_list))dlsym(
        library, "vslog2f");
    slog2_buffer_set_config_t config = {.num_buffers = 1,
                                        .buffer_set_name = name,
                                        .verbosity_level = SLOG2_INFO,
                                        .buffer_config = {{"events", 4}}};
    slog2_buffer_t buffer = NULL;
    if (!enroll || !qf_log_write || enroll(&config, &buffer, 0) == -1)
        return;
    qf_log_buffer = buffer;
}
static void qf_log(int severity, const char *format, ...) __attribute__((format(printf, 2, 3)));
static void qf_log(int severity, const char *format, ...)
{
    if (!qf_log_buffer)
        return;
    va_list arguments;
    va_start(arguments, format);
    qf_log_write(qf_log_buffer, 0, (_Uint8t)severity, format, arguments);
    va_end(arguments);
}
