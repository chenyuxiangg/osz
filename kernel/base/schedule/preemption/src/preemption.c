#include "preemption.h"
#include "err.h"
#include "schedule.h"
#include "pri_queue.h"
#include "task.h"

BOOL g_need_preemp = FALSE;
BOOL g_int_active = FALSE;
BOOL g_is_positive_schechule = FALSE;

/*
* WARNING: DONT MODIFY THIS VARIANT.
*   this variant used to keep a0 when use os_preemp_reschedule
*   becuase a0 will submit to inner_task_handler.
*/
STATIC UINT32 g_keep_a0 = 0xffffffff;

VOID SECTION_KERNEL_INIT_TEXT os_preemp_sched_init(VOID)
{
    UINT16 idle_task_id = -1;
    UINT32 ret = osz_create_idle_task(&idle_task_id);
    if (ret != OS_OK) {
        /* 初始化失败是最该留证据的一类：后面所有调度都会因为没有 idle 任务而失真，
         * 但现场只剩「系统能用但行为怪」这一个模糊现象。 */
        (void)OSZ_ERR_RAISE(ret);
        return;
    }
    UINT16 app_task_id = -1;
    ret = osz_create_app_task(&app_task_id);
    if (ret != OS_OK) {
        (void)OSZ_ERR_RAISE(ret);
        return;
    }
    TASK_STATUS_CLEAN(idle_task_id, TSK_FLAG_READY);
    TASK_STATUS_SET(idle_task_id, TSK_FLAG_RUNNING);
    pri_queue_dequeue(TASK_PRIORITY(idle_task_id), TASK_LIST(idle_task_id, ready));
    gp_new_task = osz_get_taskcb_by_tid(idle_task_id);
}
MODULE_INIT(os_preemp_sched_init, l2)

UINT32 os_preemp_keep_a0(VOID)
{
    return g_keep_a0;
}

BOOL is_need_preemp(VOID)
{
    UINT32 intSave = 0;
    SCHEDULE_LOCK(&intSave);
    if (!g_need_preemp) {
        SCHEDULE_UNLOCK(intSave);
        return g_need_preemp;
    }
    UINT16 cur_task_id = osz_get_current_tid();
    DLINK_NODE *dn = pri_queue_top(pri_queue_get_bitmap_low_bit());
    if (dn == NULL) {
        SCHEDULE_UNLOCK(intSave);
        g_need_preemp = FALSE;
        return g_need_preemp;
    }
    osz_task_t *tmp = STRUCT_ENTRY(osz_task_t, tsk_list_ready, dn);
    UINT16 tmp_id = osz_get_task_id_by_task_cb(tmp);
    if (tmp_id == cur_task_id || TASK_PRIORITY(tmp_id) > TASK_PRIORITY(cur_task_id)) {
        g_need_preemp = FALSE;
    } else {
        gp_new_task = tmp;
    }
    SCHEDULE_UNLOCK(intSave);
    return g_need_preemp;
}

VOID os_preemp_set_int_active()
{
    g_int_active = TRUE;
}

VOID os_preemp_clr_int_active()
{
    g_int_active = FALSE;
}

VOID os_preemp_schedule_with_pm(VOID)
{
    UINT32 intSave = 0;
    SCHEDULE_LOCK(&intSave);
    g_is_positive_schechule = FALSE;
    UINT16 new_task_id = osz_get_task_id_by_task_cb(gp_new_task);
    UINT16 cur_task_id = osz_get_current_tid();

    if ((TASK_STATE(cur_task_id) & TSK_FLAG_RUNNING) == TSK_FLAG_RUNNING) {
        TASK_STATUS_CLEAN(cur_task_id, TSK_FLAG_RUNNING);
        TASK_STATUS_SET(cur_task_id, TSK_FLAG_READY);
        pri_queue_enqueue(TASK_PRIORITY(cur_task_id), TASK_LIST(cur_task_id, ready), EQ_MODE_TAIL);
    }

    TASK_STATUS_CLEAN(new_task_id, TSK_FLAG_READY);
    TASK_STATUS_SET(new_task_id, TSK_FLAG_RUNNING);
    pri_queue_dequeue(TASK_PRIORITY(new_task_id), TASK_LIST(new_task_id, ready));
    SCHEDULE_UNLOCK(intSave);
}

VOID os_preemp_reschedule(VOID)
{
    UINT32 intSave = 0;
    SCHEDULE_LOCK(&intSave);
    g_is_positive_schechule = TRUE;
    DLINK_NODE *dn = pri_queue_top(pri_queue_get_bitmap_low_bit());
    gp_new_task = STRUCT_ENTRY(osz_task_t, tsk_list_ready, dn);
    UINT16 new_task_id = osz_get_task_id_by_task_cb(gp_new_task);
    TASK_STATUS_CLEAN(new_task_id, TSK_FLAG_READY);
    TASK_STATUS_SET(new_task_id, TSK_FLAG_RUNNING);
    pri_queue_dequeue(TASK_PRIORITY(new_task_id), TASK_LIST(new_task_id, ready));
    schedule();
    SCHEDULE_UNLOCK(intSave);
}