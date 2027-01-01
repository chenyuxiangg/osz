#ifndef __INNER_SHELL_ERR_H__
#define __INNER_SHELL_ERR_H__
#include "err.h"

#define SHELL_BASE_ERR                          (OSZ_E(OSZ_SS_SHELL, 0))   /* 子系统 SHELL；低位基址改由编码宏生成，只剩低位空位，子码仍可直接 | */
#define SHELL_BUFFER_FULL_ERR                   (SHELL_BASE_ERR | 0x1)
#define SHELL_CMD_KEY_OVER_LEN_ERR              (SHELL_BASE_ERR | 0x2)
#define SHELL_PARAMS_NAME_INVALID_ERR           (SHELL_BASE_ERR | 0x3)
#define SHELL_PARAMS_CALLBACK_INVALID_ERR       (SHELL_BASE_ERR | 0x4)
#define SHELL_FIFO_READ_ERR                     (SHELL_BASE_ERR | 0x5)

#endif