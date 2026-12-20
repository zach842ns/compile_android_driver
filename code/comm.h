#ifndef _COMM_H_
#define _COMM_H_

typedef struct _COPY_MEMORY
{
	pid_t pid;
	uintptr_t addr;
	void *buffer;
	size_t size;
} COPY_MEMORY, *PCOPY_MEMORY;

typedef struct _MODULE_BASE
{
	pid_t pid;
	char *name;
	uintptr_t base;
} MODULE_BASE, *PMODULE_BASE;

/* ===== 硬件断点（与 123 DEV 通道 DEV_HW_BP_INFO 完全一致，10 组寄存器） ===== */
typedef struct _HW_BP_INFO
{
	pid_t pid;
	uintptr_t addr;
	int type;      /* 1=R 2=W 3=RW 4=X */
	int len;       /* 1/2/4/8，执行断点强制按 4 处理 */

	bool is_write_gp_regs;
	int gp_reg_count;
	int gp_reg_indices[10];
	uint64_t gp_reg_values[10];

	bool is_write_fp_regs;
	int fp_reg_count;
	int fp_reg_indices[10];
	uint64_t fp_reg_values[10][2];
} HW_BP_INFO, *PHW_BP_INFO;

enum OPERATIONS
{
	OP_INIT_KEY = 0xC00,
	OP_READ_MEM = 0xC01,
	OP_WRITE_MEM = 0xC02,
	OP_MODULE_BASE = 0xC03,
	OP_GET_VERSION = 0xC04,   /* 查询驱动版本，修复版 >= 0x0901 */

	/* 123 DEV 通道硬件断点命令 */
	OP_HWBP_ADD     = 0x804,   /* 安装断点 */
	OP_HWBP_ENABLE  = 0x806,   /* 启用 + 带新寄存器值（= 追踪更新目标） */
	OP_HWBP_CLEAR   = 0x807,   /* 停止写寄存器（不写 0） */
	OP_HWBP_DISABLE = 0x809,   /* 停用并卸载断点 */

	/* 隐藏增强 */
	OP_HIDE_PROCESS    = 0x810, /* 未实现，返回 -EOPNOTSUPP */
	OP_RECOVER_PROCESS = 0x811, /* 未实现，返回 -EOPNOTSUPP */
	OP_HIDE_DEVICE     = 0x812, /* 认证后主动摘除 /dev 与 sysfs 条目 */
};

/*
 * 用户态 OP_INIT_KEY 必须发送同一个字符串；可以通过 insmod 参数
 * `auth_key=...` 覆盖，不传时使用下面的默认值。
 * 修改这里后记得同步用户态。
 */
#define DEV_AUTH_KEY "c8f1d2e3-4b5a-6978-8c9d-0e1f2a3b4c5d"

#endif
