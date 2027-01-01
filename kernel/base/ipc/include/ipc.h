#ifndef __IPC_H__
#define __IPC_H__
#include "comm.h"
#include "sz_obj.h"

/*
 * dlink.h 原先是通过 object.h 间接带进来的（object.h 里那套已删除的
 * osz_obj_t 用 dlink 节点挂池链表）。现在 IPC 自己要用 osz_list_t 做
 * 等待队列，就必须**显式**包含 —— 依赖别人的传递包含是典型的
 * "今天能编过、明天别人一改头文件就炸"，而且报错位置会指在无关的行上。
 */
#include "dlink.h"

/*
 * IPC 公共前置（S2.6 句柄化之后）
 * ===============================
 *
 * 变化的核心：IPC 对象的身份从**裸指针**换成了**句柄**（osz_hdl_t）。
 *
 * 为什么必须换：裸指针做身份有一个无法修补的漏洞 —— 槽被复用后，旧指针
 * 指向的是一块"完全合法的新对象"。调用方 A 已经 delete 了自己的信号量，
 * 而那块内存此刻属于 B；A 手里残留的指针执行 post，会静默作用到 B 身上，
 * 两个 owner 同时改一个对象，最终表现为"计数值莫名其妙不对"。
 * 句柄带 20 bit 代际，旧句柄在槽复用后必然对不上，解析直接失败。
 *
 * 结构变化：原先首字段是 24 B 的 osz_obj_t（含 dlink 节点、module 指针、
 * 名字数组），现在换成 8 B 的 sz_obj_t。name 移进本结构体自己持有，
 * 模块归属由池号表达（pool 5/6/7 各一种类型），不再需要 module 指针。
 * 整个 IPC 对象从 40 B 降到 32 B。
 *
 * 保留 attr 里的 create_type：它决定 delete 时走"回池"还是别的路径，
 * 是子类自己的策略，sz_obj 不该知道。
 */

#define IPC_USED                0x1
#define IPC_NOT_USED            0x0

/* MTX 的"无人持锁"。用 0xFFFF 而不是 0：0 是合法任务号，
 * 用它当哨兵会让"0 号任务持锁"与"无人持锁"无法区分。 */
#define OSZ_IPC_OWNER_NONE      0xFFFFu

typedef enum __osz_ipc_obj_type_t {
    IPC_NONE_OBJECT = 0,
    IPC_EVENTS,
    IPC_SEM,
    IPC_MUTEX,
    IPC_MAIL_BOX,
    IPC_MSG_QUEUE,
} osz_ipc_obj_type_t;

typedef enum __osz_ipc_obj_create_type_t {
    IPC_NO_CREATE = 0,
    IPC_STATIC_CREATE,
    IPC_DYNAMIC_CREATE,
} osz_ipc_obj_create_type_t;

/*
 * 对象类型码 <-> sz_obj 类型码的映射。
 *
 * 两套编号刻意不合并：IPC 的 osz_ipc_obj_type_t 是**子类语义**
 * （SEM/EVT/MTX 三选一），sz_obj 的 OSZ_OT_* 是**池类型**（含 TASK/SLAB 等）。
 * 合并会让"新增一种 IPC 子类"变成"改对象底座的编号表"，两件事的变更频率
 * 差一个数量级。这里用显式映射把耦合收在三个宏里。
 */
#define IPC_TYPE_TO_OBJ_TYPE(t) (((t) == IPC_SEM)   ? OSZ_OT_SEM : \
                                 ((t) == IPC_EVENTS)? OSZ_OT_EVT : \
                                 ((t) == IPC_MUTEX) ? OSZ_OT_MTX : OSZ_OT_FREE)

#define OBJ_TYPE_TO_IPC_TYPE(t) (((t) == OSZ_OT_SEM) ? IPC_SEM : \
                                 ((t) == OSZ_OT_EVT) ? IPC_EVENTS : \
                                 ((t) == OSZ_OT_MTX) ? IPC_MUTEX : IPC_NONE_OBJECT)

/*
 * 池号分配（设计文档 §4.1）：sem=5 / evt=6 / mtx=7，每池一种类型。
 * 一池一类型消掉了"取到一个槽还得猜它是哪种对象"的问题。
 */
#define OSZ_POOL_SEM            5u
#define OSZ_POOL_EVT            6u
#define OSZ_POOL_MTX            7u

typedef struct __osz_ipc_t {
    /*
     * 8 B 对象头，**必须位于偏移 0**：sz_obj 拿到的是基类指针，靠这个前缀
     * 读 type/state/owner，再在同一临界区里转成子类指针。
     */
    sz_obj_t   supper;

    struct {
        uint32_t   ipc_create_type : 2;   /* IPC_STATIC_CREATE / DYNAMIC */
        uint32_t   ipc_type : 4;          /* osz_ipc_obj_type_t，子类自检用 */
        uint32_t   ipc_obj_used : 1;      /* 与 supper.state 的镜像，供子类快查 */
        uint32_t   ipc_mutex_origin_pri : 8;
        uint32_t   ipc_mutex_reentrant_cnt : 5;
        uint32_t   reserv : 12;
    } attr;

    /*
     * MTX 的**锁 owner**，与对象头 supper.owner 严格分开（S2.7b）。
     *
     * 两者语义完全不同，混用会直接放大权限：
     *   supper.owner  —— "这个对象归谁"（销毁责任主体），由 sz_obj 维护，
     *                    用于删除授权与孤儿检测；
     *   attr.owner_tid —— "这把锁现在被谁持有"，由 mutex 自己维护，
     *                    随 pend/post 变化。
     *
     * 混成一字段的后果很具体：删除校验用 supper.owner，而 pend 时又把
     * supper.owner 改成持锁任务 —— 于是**任何持锁任务都成了对象的所有者**，
     * 可以删掉别人创建并拥有的锁。这是权限越界，不是小问题。
     *
     * 语义：OSZ_IPC_OWNER_NONE 表示无人持锁。
     * 只对 MTX 有意义；SEM/EVT 恒为 NONE（它们没有"持有者"概念）。
     */
    uint16_t attr_owner_tid;
    uint16_t attr_owner_reserv;


    union {
        uint32_t events;
        uint32_t mutex;
        uint32_t sem;
        uint32_t *msg;
    } field;

    osz_list_t pend_list;

    /*
     * 名字移到这里自己持有（原先在 osz_obj_t 里）。8 B 与
     * OSZ_CFG_OBJ_NAME_MAX_LENS 对齐；不 NUL 结尾，长度由写入者保证。
     */
    uint8_t    name[OSZ_CFG_OBJ_NAME_MAX_LENS];
} osz_ipc_t;

/* 编译期自检：对象头必须在偏移 0，否则基类指针转子类会读错位置 */
SZ_STATIC_ASSERT(__builtin_offsetof(osz_ipc_t, supper) == 0U,
                 "ipc object header must sit at offset 0");

#endif
