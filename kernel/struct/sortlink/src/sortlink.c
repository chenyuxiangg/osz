#include "sortlink.h"
#include "inner_sortlink_err.h"

#define SORTLINK_MAX_TIMEOUT        (0xffffffff)
#define SORTLINK_INVALID_TIMEOUT    (0)

STATIC VOID inner_debug_sortlink(SORT_LINK *head)
{
    DLINK_NODE *iter = NULL;
    printf("head: %#x\n", (void *)head);
    DLINK_FOREACH(iter, &(PSORTLINK_LIST(head))) {
        SORT_LINK * sl = STRUCT_ENTRY(SORT_LINK, list, iter);
        printf("next: %#x\n", (void *)sl);
    }
}

STATIC SORT_LINK *inner_get_next_sort_link(SORT_LINK *link)
{
    DLINK_NODE *dl = &PSORTLINK_LIST(link);
    DLINK_NODE *next = dl->next;
    SORT_LINK *sl = STRUCT_ENTRY(SORT_LINK, list, next);
    return sl;
}

UINT32 sortlink_init(SORT_LINK *head)
{
    ASSERT(head);
    dlink_init(&(PSORTLINK_LIST(head)));
    PSORTLINK_TIMEOUT(head) = SORTLINK_MAX_TIMEOUT;
    return OS_OK;
}

UINT32 sortlink_insert(SORT_LINK *head, SORT_LINK *link)
{
    ASSERT(link);
    DLINK_NODE *iter = NULL;
    if (PSORTLINK_TIMEOUT(link) == SORTLINK_INVALID_TIMEOUT) {
        return SORTLINK_TIMEOUT_INVALID;
    }
    if (DLINK_EMPTY(&(PSORTLINK_LIST(head)))) {
        dlink_insert_tail(&(PSORTLINK_LIST(head)), &(PSORTLINK_LIST(link)));
        return OS_OK;
    }
    DLINK_FOREACH(iter, &(PSORTLINK_LIST(head))) {
        SORT_LINK * sl = STRUCT_ENTRY(SORT_LINK, list, iter);
        if (PSORTLINK_TIMEOUT(sl) <= PSORTLINK_TIMEOUT(link)) {
            PSORTLINK_TIMEOUT(link) -= PSORTLINK_TIMEOUT(sl);
        } else {
            PSORTLINK_TIMEOUT(sl) -= PSORTLINK_TIMEOUT(link);
            dlink_insert_head(&(PSORTLINK_LIST(sl)), &(PSORTLINK_LIST(link)));
            break;
        }
    }
    if (iter == &PSORTLINK_LIST(head)) {
        dlink_insert_head(&(PSORTLINK_LIST(head)), &(PSORTLINK_LIST(link)));
    }
    return OS_OK;
}

UINT32 sortlink_delete(SORT_LINK *head, SORT_LINK *link)
{
    ASSERT(head);
    ASSERT(link);

    SORT_LINK *next_sl = inner_get_next_sort_link(link);
    /* 被删节点的后继是「头哨兵」时（即删的是尾节点），哨兵存的是
     * SORTLINK_MAX_TIMEOUT（表示无穷），不能把 delta 折进去：0xFFFFFFFF + 1
     * 会回绕成 0，哨兵随即被 tick 当成到期任务，inner_task_check_timeout /
     * inner_swtmr_check_timeout 的 do-while 会一直处理哨兵自身
     * （head.next == &head，永远不为 NULL）而死循环，且全程持中断锁。 */
    if (next_sl != head) {
        PSORTLINK_TIMEOUT(next_sl) += PSORTLINK_TIMEOUT(link);
    }
    dlink_del_node(&(PSORTLINK_LIST(link)));
    return OS_OK;
}