#include "process.h"
#include <linux/sched.h>
#include <linux/sched/mm.h>
#include <linux/sched/task.h>
#include <linux/module.h>
#include <linux/mm.h>
#include <linux/version.h>
#include <linux/pid.h>
#include <linux/fs.h>
#include <linux/dcache.h>
#include <linux/rwsem.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/elf.h>
#include <linux/limits.h>

/* 兼容旧内核版本的 mmap 锁 API */
#if LINUX_VERSION_CODE < KERNEL_VERSION(5, 8, 0)
#define mmap_read_lock(mm)    down_read(&(mm)->mmap_sem)
#define mmap_read_unlock(mm)  up_read(&(mm)->mmap_sem)
#endif

#define ARC_PATH_MAX 256
#define MAX_ELF_CAND 256

/*
 * Android 13 的很多应用把 .so 直接映射在 APK 里，vma->vm_file 的
 * basename 是 base.apk 而不是 libxxx.so。这里读 ELF 的 DT_SONAME
 * 作为回退识别方式。
 */
static bool read_elf_soname(struct task_struct *task, unsigned long base,
			    const char *want)
{
	Elf64_Ehdr eh;
	Elf64_Phdr *ph = NULL;
	unsigned long load_bias = base;
	unsigned long strtab = 0;
	u64 soname = 0;
	bool have_soname = false;
	size_t phsz;
	int i, ret = 0;

	if (access_process_vm(task, base, &eh, sizeof(eh), FOLL_FORCE) !=
	    sizeof(eh))
		return false;

	if (memcmp(eh.e_ident, ELFMAG, SELFMAG) != 0)
		return false;
	if (eh.e_ident[EI_CLASS] != ELFCLASS64 || eh.e_type != ET_DYN)
		return false;
	if (eh.e_phnum == 0 || eh.e_phnum > 64 ||
	    eh.e_phentsize != sizeof(Elf64_Phdr))
		return false;
	if (eh.e_phoff > ULONG_MAX - base)
		return false;

	phsz = (size_t)eh.e_phnum * sizeof(*ph);
	ph = kmalloc(phsz, GFP_KERNEL);
	if (!ph)
		return false;

	if (access_process_vm(task, base + eh.e_phoff, ph, phsz, FOLL_FORCE) !=
	    phsz)
		goto out;

	for (i = 0; i < eh.e_phnum; i++) {
		if (ph[i].p_type == PT_LOAD && ph[i].p_offset == 0) {
			if (ph[i].p_vaddr <= base)
				load_bias = base - ph[i].p_vaddr;
			break;
		}
	}

	for (i = 0; i < eh.e_phnum; i++) {
		unsigned long dyn_addr;
		size_t dyn_size, off;

		if (ph[i].p_type != PT_DYNAMIC || ph[i].p_memsz == 0)
			continue;
		if (ph[i].p_vaddr > ULONG_MAX - load_bias)
			continue;

		dyn_addr = load_bias + ph[i].p_vaddr;
		dyn_size = min_t(size_t, (size_t)ph[i].p_memsz,
				 64 * sizeof(Elf64_Dyn));

		for (off = 0; off + sizeof(Elf64_Dyn) <= dyn_size;
		     off += sizeof(Elf64_Dyn)) {
			Elf64_Dyn dyn;

			if (access_process_vm(task, dyn_addr + off, &dyn,
					      sizeof(dyn), FOLL_FORCE) != sizeof(dyn))
				break;
			if (dyn.d_tag == DT_NULL)
				break;
			if (dyn.d_tag == DT_STRTAB) {
				if (load_bias > ULONG_MAX - dyn.d_un.d_ptr)
					break;
				strtab = load_bias + dyn.d_un.d_ptr;
			} else if (dyn.d_tag == DT_SONAME) {
				soname = dyn.d_un.d_ptr;
				have_soname = true;
			}
			if (strtab && have_soname) {
				char sbuf[256];
				int n;

				if (soname > ULONG_MAX - strtab)
					goto out;
				n = access_process_vm(task, strtab + soname,
						      sbuf, sizeof(sbuf) - 1,
						      FOLL_FORCE);
				if (n > 0) {
					sbuf[n] = '\0';
					if (strcmp(sbuf, want) == 0)
						ret = 1;
				}
				goto out;
			}
		}
	}

out:
	kfree(ph);
	return ret == 1;
}

uintptr_t getModuleBase(pid_t pid, char *name)
{
	struct pid *pid_struct;
	struct task_struct *task;
	struct mm_struct *mm;
	struct vm_area_struct *vma;
	uintptr_t base_addr = 0;
	unsigned long *cand;
	int ncand = 0, i;
#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 1, 0))
	struct vma_iterator vmi;
#endif

	if (!name || !name[0])
		return 0;

	pid_struct = find_get_pid(pid);
	if (!pid_struct)
		return 0;

	task = get_pid_task(pid_struct, PIDTYPE_PID);
	put_pid(pid_struct);
	if (!task)
		return 0;

	mm = get_task_mm(task);
	if (!mm) {
		put_task_struct(task);
		return 0;
	}

	cand = kmalloc_array(MAX_ELF_CAND, sizeof(*cand), GFP_KERNEL);
	if (!cand) {
		mmput(mm);
		put_task_struct(task);
		return 0;
	}

	mmap_read_lock(mm);

#if (LINUX_VERSION_CODE >= KERNEL_VERSION(6, 1, 0))
	vma_iter_init(&vmi, mm, 0);
	for_each_vma(vmi, vma)
#else
	for (vma = mm->mmap; vma; vma = vma->vm_next)
#endif
	{
		char buf[ARC_PATH_MAX];
		char *path_nm;
		const char *basename;

		if (!vma->vm_file)
			continue;

		path_nm = d_path(&vma->vm_file->f_path, buf, ARC_PATH_MAX - 1);
		if (IS_ERR(path_nm))
			continue;
		basename = kbasename(path_nm);

		if (strcmp(basename, name) == 0) {
			base_addr = vma->vm_start -
				    ((unsigned long)vma->vm_pgoff << PAGE_SHIFT);
			break;
		}

		if (strstr(basename, ".apk") && ncand < MAX_ELF_CAND)
			cand[ncand++] = vma->vm_start;
	}

	mmap_read_unlock(mm);
	mmput(mm);

	if (!base_addr) {
		for (i = 0; i < ncand; i++) {
			if (read_elf_soname(task, cand[i], name)) {
				base_addr = cand[i];
				break;
			}
		}
	}

	kfree(cand);
	put_task_struct(task);
	return base_addr;
}
