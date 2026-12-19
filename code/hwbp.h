#ifndef _HWBP_H
#define _HWBP_H

#include "comm.h"

bool hwbp_add(HW_BP_INFO *info);
bool hwbp_enable(HW_BP_INFO *info);
bool hwbp_clear(void);
bool hwbp_disable(HW_BP_INFO *info);
void hwbp_cleanup(void);

#endif
