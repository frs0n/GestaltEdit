#ifndef GX_PROBE_SHIM_H
#define GX_PROBE_SHIM_H

#include <stddef.h>

/// 用公开的 libxpc 判断某个 mach 服务能不能连上。
/// 返回 0 = 连接建立且超时内没有错误（reachable）；1 = 收到 XPC error（被拒/不存在）；
/// -2 = 运行时符号缺失。out 里是可读文本。
///
/// 注意：SDK 把 xpc_connection_create_mach_service 标成了 iOS unavailable，
/// 所以这里全部走 dlsym，避免编译期可用性检查。
int gx_xpc_probe(const char *name, int timeout_ms, char *out, size_t outlen);

/// 内核控制 socket 探测：0 = connect 成功，-1 = 失败（out 里是 errno 文本）。
int gx_kctl_probe(const char *name, char *out, unsigned long outlen);

/// necp_open(0)：返回 0 = 成功，>0 = errno，-1000 = 符号不存在。
int gx_necp_open_probe(void);

/// open("/dev/pf", O_RDWR)：返回 0 = 成功，>0 = errno。
int gx_pf_open_probe(void);

/// sandbox_init(profile, SANDBOX_NAMED)：0 = 成功替换 profile，>0 = errno，-1000 = 符号缺失。
int gx_sandbox_init_probe(const char *profile);

#endif
