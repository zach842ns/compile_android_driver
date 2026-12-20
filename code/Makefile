
obj-m := Arlo.o
Arlo-objs := entry.o memory.o process.o hwbp.o

# 必须改成手机对应的 Android 内核源码树；当前这台手机是 5.15.180-android13-8-OuPi-26w07f，
# 不能用 5.10 的源码/头文件，否则模块 vermagic 不匹配无法 insmod。
KDIR ?= /path/to/android-kernel-5.15.180-android13-8-OuPi-26w07f

PWD := $(shell pwd)


all:
	$(MAKE) -C $(KDIR) M=$(PWD) ARCH=arm64 LLVM=1 LLVM_IAS=1 modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) ARCH=arm64 LLVM=1 clean
	rm -f *.ko *.o *.mod *.mod.c .*.cmd modules.order Module.symvers

.PHONY: all clean
