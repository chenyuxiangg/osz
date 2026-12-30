include $(COMM_MK)

MODULE_NAME := schedule
MODULE := libschedule.a

# 与其他模块保持一致：LOCAL_FLAGS 在这里初始化，之后再 += 。
# 原先这一行被放在文件末尾（即两个 += 之后），等于把刚加的头文件路径全部清空；
# config.mk 里的 OSZ_INCLUDE 恰好覆盖了同样的目录，所以一直没暴露。
LOCAL_FLAGS :=
ifeq ($(OSZ_CFG_PREEMPTION), y)
C_SRCS := $(wildcard preemption/src/*.c)
C_SRCS += $(wildcard preemption/priority_queue/src/*.c)
LOCAL_FLAGS += -I$(G_KERNEL_BASE_PATH)/schedule/preemption/include
LOCAL_FLAGS += -I$(G_KERNEL_BASE_PATH)/schedule/preemption/priority_queue/include
endif
S_SRCS := $(wildcard src/*.S)
OBJS := $(patsubst %.c, %.o, $(C_SRCS))
OBJS += $(patsubst %.S, %.o, $(S_SRCS))

include $(MODULE_MK)
