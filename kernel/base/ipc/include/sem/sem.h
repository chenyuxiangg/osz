#ifndef __SEM_H__
#define __SEM_H__
#include "err.h"
#include "comm.h"
#include "ipc.h"

typedef osz_ipc_t osz_sem_t;

#define SEM_BASE_ERR                          (OSZ_E(OSZ_SS_SEM, 0))   /* 子系统 SEM；低位基址改由编码宏生成，只剩低位空位，子码仍可直接 | */
#define SEM_CREATE_OUTTER_NOT_NULL_ERR              (SEM_BASE_ERR | 0x1)
#define SEM_CREATE_OUTTER_MALLOC_FAIL_ERR           (SEM_BASE_ERR | 0x2)
#define SEM_DELETE_NULL_OBJ_ERR                     (SEM_BASE_ERR | 0x3)
#define SEM_PEND_NULL_OBJ_ERR                       (SEM_BASE_ERR | 0x4)
#define SEM_PEND_OBJ_NOT_SEM_ERR                    (SEM_BASE_ERR | 0x5)
#define SEM_PEND_OBJ_NOT_USED_ERR                   (SEM_BASE_ERR | 0x6)
#define SEM_PEND_NOT_SEM_TYPE_ERR                   (SEM_BASE_ERR | 0x7)
#define SEM_PEND_NO_WAIT_ERR                        (SEM_BASE_ERR | 0x8)
#define SEM_POST_NUM_OVER_ERR                       (SEM_BASE_ERR | 0x9)
#define SEM_POST_WAIT_TASK_ERR                      (SEM_BASE_ERR | 0xA)

/*
 * 对外接口（S2.6 句柄化）：一律收发 osz_hdl_t。
 *
 * 为什么不再暴露 osz_sem_t*：裸指针做身份时，槽复用会让旧指针指向一块
 * "完全合法的新对象"，调用方的迟到操作静默打到别人身上。句柄带 20 bit
 * 代际，复用后必然对不上，解析直接失败。
 *
 * 裸指针只在库内部、同一个关中断区间里存在，不作为公共类型出现。
 */
uint32_t osz_sem_init(uint8_t *name, uint8_t name_size, uint32_t val, osz_hdl_t *outter);
uint32_t osz_sem_pend(osz_hdl_t hdl, uint32_t timeout);
uint32_t osz_sem_post(osz_hdl_t hdl);
uint32_t osz_sem_create(uint8_t *name, uint8_t name_size, uint32_t val, osz_hdl_t *outter);
uint32_t osz_sem_delete(osz_hdl_t hdl);
uint32_t osz_sem_detach(osz_hdl_t hdl);

#endif