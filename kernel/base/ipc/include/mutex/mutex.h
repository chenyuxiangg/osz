#ifndef __MUTEX_H__
#define __MUTEX_H__
#include "err.h"

#include "comm.h"
#include "ipc.h"

typedef osz_ipc_t osz_mutex_t;

#define MUTEX_BASE_ERR                          (OSZ_E(OSZ_SS_MTX, 0))   /* 子系统 MTX；低位基址改由编码宏生成，只剩低位空位，子码仍可直接 | */
#define MUTEX_CREATE_OUTTER_NOT_NULL_ERR              (MUTEX_BASE_ERR | 0x1)
#define MUTEX_CREATE_OUTTER_MALLOC_FAIL_ERR           (MUTEX_BASE_ERR | 0x2)
#define MUTEX_DELETE_NULL_OBJ_ERR                     (MUTEX_BASE_ERR | 0x3)
#define MUTEX_CHECK_NULL_OBJ_ERR                      (MUTEX_BASE_ERR | 0x4)
#define MUTEX_CHECK_OBJ_NOT_MUTEX_ERR                 (MUTEX_BASE_ERR | 0x5)
#define MUTEX_CHECK_OBJ_NOT_USED_ERR                  (MUTEX_BASE_ERR | 0x6)
#define MUTEX_CHECK_NOT_MUTEX_TYPE_ERR                (MUTEX_BASE_ERR | 0x7)
#define MUTEX_PEND_NO_WAIT_ERR                        (MUTEX_BASE_ERR | 0x8)
#define MUTEX_POST_NUM_OVER_ERR                       (MUTEX_BASE_ERR | 0x9)
#define MUTEX_POST_WAIT_TASK_ERR                      (MUTEX_BASE_ERR | 0xA)
#define MUTEX_POST_REENTRANT_ERR                      (MUTEX_BASE_ERR | 0xB)

/* S2.6 句柄化：对外一律收发 osz_hdl_t，理由见 ipc.h 顶部 */
uint32_t osz_mutex_init(uint8_t *name, uint8_t name_size, uint32_t val, osz_hdl_t *outter);
uint32_t osz_mutex_create(uint8_t *name, uint8_t name_size, osz_hdl_t *outter);
uint32_t osz_mutex_pend(osz_hdl_t hdl, uint32_t timeout);
uint32_t osz_mutex_post(osz_hdl_t hdl);
uint32_t osz_mutex_delete(osz_hdl_t hdl);
uint32_t osz_mutex_detach(osz_hdl_t hdl);
#endif