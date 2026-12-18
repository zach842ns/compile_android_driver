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
	int len;       /* 1/2/4/8 */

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

	/* 123 DEV 通道硬件断点命令 */
	OP_HWBP_ADD     = 0x804,   /* 安装断点 */
	OP_HWBP_ENABLE  = 0x806,   /* 启用 + 带新寄存器值（= 追踪更新目标） */
	OP_HWBP_CLEAR   = 0x807,   /* 停止写寄存器（不写 0） */
	OP_HWBP_DISABLE = 0x809,   /* 停用并卸载断点 */

	/* 隐藏增强 */
	OP_HIDE_PROCESS    = 0x810,
	OP_RECOVER_PROCESS = 0x811,
};

#endif
