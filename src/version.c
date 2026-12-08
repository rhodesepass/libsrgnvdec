/*
 * 版本字符串走函数而不是宏：它不是构建分支，没必要出现在调用方的 -D 里，
 * 而且带引号的宏在 pkg-config 的 Cflags 里转义规则很难写对。
 */

#include "vdec.h"

const char *srgnvdec_version(void)
{
	return SRGNVDEC_VERSION_STR;
}
