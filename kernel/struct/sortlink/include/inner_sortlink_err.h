#ifndef __INNER_SORTLINK_ERR_H__
#define __INNER_SORTLINK_ERR_H__
#include "err.h"

#define SORTLINK_BASE_ERR                          (OSZ_E(OSZ_SS_SORTLINK, 0))   /* 子系统 SORTLINK；低位基址改由编码宏生成，只剩低位空位，子码仍可直接 | */
#define SORTLINK_TIMEOUT_INVALID                    (SORTLINK_BASE_ERR | 0x1)

#endif