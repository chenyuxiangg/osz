#ifndef __DFX_TASK_H__
#define __DFX_TASK_H__

#include "comm.h"

#define DFX_TASK_ALL_TASK       (0xffffffff)

/*
 * 与 CMD_CALLBACK_FUNC（`void (*)(UINT32, CHAR *argv[])`）保持同一签名。
 * 原先写成 `uint8_t **argv[]`（即 uint8_t***），注册时要靠强转才编得过，
 * 调用方也得跟着瞎转 —— 类型不对就是在邀请别人解错一层指针。
 */
void_t dfx_get_task_info(uint32_t argc, CHAR *argv[]);

#endif