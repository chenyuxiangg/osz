#ifndef __ASSERT_H__
#define __ASSERT_H__

/*
 * 断言：条件为假即停机。
 *
 * 原实现是 `if ((x) == NULL) assert();` —— 只认「等于 NULL」，对整数条件
 * 恒真：ASSERT(0)、ASSERT(flags & MASK) 这类写法永远不会触发，等于没有断言。
 * 更糟的是它给出的是**假的安全感**：`ASSERT(head)` 这类指针调用恰好能用，
 * 于是这个缺陷长期没被察觉，直到出现第一个整数条件。
 *
 * 改成判「逻辑非」：指针为空、整数为 0、表达式为假，都会触发。
 * 现有全部调用点传入的都是指针，语义完全等价（空指针的!x 为真），
 * 所以这次收紧不会反转任何既有行为。
 */
#define ASSERT(x)      do { if (!(x)) { assert(); } } while (0)

void assert(void);

#endif
