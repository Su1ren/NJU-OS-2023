#ifndef SELFTEST_H__
#define SELFTEST_H__

// 本地调试/自测入口；由 os_init/os_run 调用。
// 具体测试代码在 src/selftest.c，且只在定义 DEBUG_LOCAL 时编译。
void selftest_init(void);
void selftest_run(void);

#endif
