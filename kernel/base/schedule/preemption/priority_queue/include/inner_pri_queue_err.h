#ifndef __INNER_PRI_QUEUE_ERR_H__
#define __INNER_PRI_QUEUE_ERR_H__
#include "err.h"

#define PRI_QUEUE_BASE_ERR                          (OSZ_E(OSZ_SS_PRI_QUEUE, 0))   /* 子系统 PRI_QUEUE；低位基址改由编码宏生成，只剩低位空位，子码仍可直接 | */
#define PRI_QUEUE_ENQUEUE_IN_QUEUE_ERR              (PRI_QUEUE_BASE_ERR | 0x1)

#endif