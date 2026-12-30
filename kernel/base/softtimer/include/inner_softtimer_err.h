#ifndef __INNER_SOFTTIMER_ERR_H__
#define __INNER_SOFTTIMER_ERR_H__
#include "err.h"

#define SOFTTIMER_BASE_ERR                          (OSZ_E(OSZ_SS_SWT, 0))   /* 子系统 SWT；低位基址改由编码宏生成，只剩低位空位，子码仍可直接 | */
#define SOFTTIMER_CHECK_FUNC_ERR                    (SOFTTIMER_BASE_ERR | 0x1)
#define SOFTTIMER_CHECK_NAME_ERR                    (SOFTTIMER_BASE_ERR | 0x2)
#define SOFTTIMER_CHECK_TIMEOUT_ERR                 (SOFTTIMER_BASE_ERR | 0x3)
#define SOFTTIMER_CHECK_TIMER_ATTR_ERR              (SOFTTIMER_BASE_ERR | 0x4)
#define SOFTTIMER_CHECK_TIMER_INVALID_ERR           (SOFTTIMER_BASE_ERR | 0x5)
#define SOFTTIMER_CHECK_PARAMS_NULL_ERR             (SOFTTIMER_BASE_ERR | 0x6)
#define SOFTTIMER_SWT_ID_OVER_ERR                   (SOFTTIMER_BASE_ERR | 0x8)   /* 子系统内新增：id 越界 */
#define SOFTTIMER_DEL_SWT_NOT_USED_ERR              (SOFTTIMER_BASE_ERR | 0x7)

#endif