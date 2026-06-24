/*
 * Memory helpers
 */
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>

#include "fio.h"
#ifndef FIO_NO_HAVE_SHM_H
#include <sys/shm.h>
#endif

void fio_unpin_memory(struct thread_data *td)
{
	if (td->pinned_mem) {
		dprint(FD_MEM, "unpinning %llu bytes\n", td->o.lockmem);
		if (munlock(td->pinned_mem, td->o.lockmem) < 0)
			perror("munlock");
		munmap(td->pinned_mem, td->o.lockmem);
		td->pinned_mem = NULL;
	}
}

int fio_pin_memory(struct thread_data *td)
{
	unsigned long long phys_mem;

	if (!td->o.lockmem)
		return 0;

	dprint(FD_MEM, "pinning %llu bytes\n", td->o.lockmem);

	/*
	 * Don't allow mlock of more than real_mem-128MiB
	 */
	phys_mem = os_phys_mem();
	if (phys_mem) {
		if ((td->o.lockmem + 128 * 1024 * 1024) > phys_mem) {
			td->o.lockmem = phys_mem - 128 * 1024 * 1024;
			log_info("fio: limiting mlocked memory to %lluMiB\n",
							td->o.lockmem >> 20);
		}
	}

	td->pinned_mem = mmap(NULL, td->o.lockmem, PROT_READ | PROT_WRITE,
				MAP_PRIVATE | OS_MAP_ANON, -1, 0);
	if (td->pinned_mem == MAP_FAILED) {
		perror("malloc locked mem");
		td->pinned_mem = NULL;
		return 1;
	}
	if (mlock(td->pinned_mem, td->o.lockmem) < 0) {
		perror("mlock");
		munmap(td->pinned_mem, td->o.lockmem);
		td->pinned_mem = NULL;
		return 1;
	}

	return 0;
}

static int alloc_mem_shm(struct thread_data *td, unsigned int total_mem)
{
#ifndef CONFIG_NO_SHM
	int flags = IPC_CREAT | S_IRUSR | S_IWUSR;

	if (td->o.mem_type == MEM_SHMHUGE) {
		unsigned long mask = td->o.hugepage_size - 1;

		flags |= SHM_HUGETLB;
		total_mem = (total_mem + mask) & ~mask;
	}

	td->shm_id = shmget(IPC_PRIVATE, total_mem, flags);
	dprint(FD_MEM, "shmget %u, %d\n", total_mem, td->shm_id);
	if (td->shm_id < 0) {
		td_verror(td, errno, "shmget");
		if (geteuid() != 0 && (errno == ENOMEM || errno == EPERM))
			log_err("fio: you may need to run this job as root\n");
		if (td->o.mem_type == MEM_SHMHUGE) {
			if (errno == EINVAL) {
				log_err("fio: check that you have free huge"
					" pages and that hugepage-size is"
					" correct.\n");
			} else if (errno == ENOSYS) {
				log_err("fio: your system does not appear to"
					" support huge pages.\n");
			} else if (errno == ENOMEM) {
				log_err("fio: no huge pages available, do you"
					" need to allocate some? See HOWTO.\n");
			}
		}

		return 1;
	}

	td->orig_buffer = shmat(td->shm_id, NULL, 0);
	dprint(FD_MEM, "shmat %d, %p\n", td->shm_id, td->orig_buffer);
	if (td->orig_buffer == (void *) -1) {
		td_verror(td, errno, "shmat");
		td->orig_buffer = NULL;
		return 1;
	}

	return 0;
#else
	log_err("fio: shm not supported\n");
	return 1;
#endif
}

static void free_mem_shm(struct thread_data *td)
{
#ifndef CONFIG_NO_SHM
	struct shmid_ds sbuf;

	dprint(FD_MEM, "shmdt/ctl %d %p\n", td->shm_id, td->orig_buffer);
	shmdt(td->orig_buffer);
	shmctl(td->shm_id, IPC_RMID, &sbuf);
#endif
}

static int alloc_mem_mmap(struct thread_data *td, size_t total_mem)
{
	int flags = 0;

	td->mmapfd = -1;

	if (td->o.mem_type == MEM_MMAPHUGE) {
		unsigned long mask = td->o.hugepage_size - 1;

		/* TODO: make sure the file is a real hugetlbfs file */
		if (!td->o.mmapfile)
			flags |= MAP_HUGETLB;
		total_mem = (total_mem + mask) & ~mask;
	}

	if (td->o.mmapfile) {
		if (access(td->o.mmapfile, F_OK) == 0)
			td->flags |= TD_F_MMAP_KEEP;

		td->mmapfd = open(td->o.mmapfile, O_RDWR|O_CREAT, 0644);

		if (td->mmapfd < 0) {
			td_verror(td, errno, "open mmap file");
			td->orig_buffer = NULL;
			return 1;
		}
		if (td->o.mem_type != MEM_MMAPHUGE &&
		    td->o.mem_type != MEM_MMAPSHARED &&
		    ftruncate(td->mmapfd, total_mem) < 0) {
			td_verror(td, errno, "truncate mmap file");
			td->orig_buffer = NULL;
			return 1;
		}
		if (td->o.mem_type == MEM_MMAPHUGE ||
		    td->o.mem_type == MEM_MMAPSHARED)
			flags |= MAP_SHARED;
		else
			flags |= MAP_PRIVATE;
	} else
		flags |= OS_MAP_ANON | MAP_PRIVATE;

	td->orig_buffer = mmap(NULL, total_mem, PROT_READ | PROT_WRITE, flags,
				td->mmapfd, 0);
	dprint(FD_MEM, "mmap %llu/%d %p\n", (unsigned long long) total_mem,
						td->mmapfd, td->orig_buffer);
	if (td->orig_buffer == MAP_FAILED) {
		td_verror(td, errno, "mmap");
		td->orig_buffer = NULL;
		if (td->mmapfd != 1 && td->mmapfd != -1) {
			close(td->mmapfd);
			if (td->o.mmapfile && !(td->flags & TD_F_MMAP_KEEP))
				unlink(td->o.mmapfile);
		}

		return 1;
	}

	return 0;
}

static void free_mem_mmap(struct thread_data *td, size_t total_mem)
{
	dprint(FD_MEM, "munmap %llu %p\n", (unsigned long long) total_mem,
						td->orig_buffer);
	munmap(td->orig_buffer, td->orig_buffer_size);
	if (td->o.mmapfile) {
		if (td->mmapfd != -1)
			close(td->mmapfd);
		if (!(td->flags & TD_F_MMAP_KEEP))
			unlink(td->o.mmapfile);
		free(td->o.mmapfile);
	}
}

static int alloc_mem_malloc(struct thread_data *td, size_t total_mem)
{
	td->orig_buffer = malloc(total_mem);
	dprint(FD_MEM, "malloc %llu %p\n", (unsigned long long) total_mem,
							td->orig_buffer);

	return td->orig_buffer == NULL;
}

static void free_mem_malloc(struct thread_data *td)
{
	dprint(FD_MEM, "free malloc mem %p\n", td->orig_buffer);
	free(td->orig_buffer);
}

static int alloc_mem_cudamalloc(struct thread_data *td, size_t total_mem)
{
#ifdef CONFIG_CUDA
	CUresult ret;
	char name[128];
#ifdef CONFIG_CUDA13
	CUctxCreateParams ctx_params = {};
#endif

	ret = cuInit(0);
	if (ret != CUDA_SUCCESS) {
		log_err("fio: failed initialize cuda driver api\n");
		return 1;
	}

	ret = cuDeviceGetCount(&td->gpu_dev_cnt);
	if (ret != CUDA_SUCCESS) {
		log_err("fio: failed get device count\n");
		return 1;
	}
	dprint(FD_MEM, "found %d GPU devices\n", td->gpu_dev_cnt);

	if (td->gpu_dev_cnt == 0) {
		log_err("fio: no GPU device found. "
			"Can not perform GPUDirect RDMA.\n");
		return 1;
	}

	td->gpu_dev_id = td->o.gpu_dev_id;
	ret = cuDeviceGet(&td->cu_dev, td->gpu_dev_id);
	if (ret != CUDA_SUCCESS) {
		log_err("fio: failed get GPU device\n");
		return 1;
	}

	ret = cuDeviceGetName(name, sizeof(name), td->gpu_dev_id);
	if (ret != CUDA_SUCCESS) {
		log_err("fio: failed get device name\n");
		return 1;
	}
	dprint(FD_MEM, "dev_id = [%d], device name = [%s]\n", \
	       td->gpu_dev_id, name);

#ifdef CONFIG_CUDA13
	ret = cuCtxCreate(&td->cu_ctx, &ctx_params, CU_CTX_MAP_HOST, td->cu_dev);
#else
	ret = cuCtxCreate(&td->cu_ctx, CU_CTX_MAP_HOST, td->cu_dev);
#endif
	if (ret != CUDA_SUCCESS) {
		log_err("fio: failed to create cuda context: %d\n", ret);
		return 1;
	}

	ret = cuMemAlloc(&td->dev_mem_ptr, total_mem);
	if (ret != CUDA_SUCCESS) {
		log_err("fio: cuMemAlloc %zu bytes failed\n", total_mem);
		return 1;
	}
	td->orig_buffer = (void *) td->dev_mem_ptr;

	dprint(FD_MEM, "cudaMalloc %llu %p\n",				\
	       (unsigned long long) total_mem, td->orig_buffer);
	return 0;
#else
	return -EINVAL;
#endif
}

static void free_mem_cudamalloc(struct thread_data *td)
{
#ifdef CONFIG_CUDA
	if (td->dev_mem_ptr)
		cuMemFree(td->dev_mem_ptr);

	if (cuCtxDestroy(td->cu_ctx) != CUDA_SUCCESS)
		log_err("fio: failed to destroy cuda context\n");
#endif
}

#ifdef CONFIG_LINUX_DMA_HEAP
#include <linux/dma-heap.h>
#include <sys/ioctl.h>

static int alloc_mem_dmabuf(struct thread_data *td, size_t total_mem)
{
	const char *heap_path = td->o.mmapfile ? td->o.mmapfile : "/dev/dma_heap/system";
	int heap_fd;
	struct dma_heap_allocation_data data;
	int ret;

	total_mem = (total_mem + page_mask) & ~page_mask;
	td->mmapfd = -1;

	heap_fd = open(heap_path, O_RDONLY | O_CLOEXEC);
	if (heap_fd < 0) {
		td_verror(td, errno, "open dma-buf heap");
		log_err("fio: failed to open dma-buf heap %s: %s\n", heap_path, strerror(errno));
		return 1;
	}

	memset(&data, 0, sizeof(data));
	data.len = total_mem;
	data.fd_flags = O_RDWR | O_CLOEXEC;
	data.heap_flags = 0;

	ret = ioctl(heap_fd, DMA_HEAP_IOCTL_ALLOC, &data);
	close(heap_fd);

	if (ret < 0) {
		td_verror(td, errno, "ioctl dma-buf alloc");
		log_err("fio: dma-buf allocation failed from %s: %s\n", heap_path, strerror(errno));
		return 1;
	}

	td->mmapfd = data.fd;

	td->orig_buffer = mmap(NULL, total_mem, PROT_READ | PROT_WRITE, MAP_SHARED,
				td->mmapfd, 0);
	dprint(FD_MEM, "dmabuf mmap %llu/%d %p\n", (unsigned long long) total_mem,
						td->mmapfd, td->orig_buffer);
	if (td->orig_buffer == MAP_FAILED) {
		td_verror(td, errno, "dma-buf mmap");
		td->orig_buffer = NULL;
		close(td->mmapfd);
		td->mmapfd = -1;
		return 1;
	}

	return 0;
}

static void free_mem_dmabuf(struct thread_data *td, size_t total_mem)
{
	total_mem = (total_mem + page_mask) & ~page_mask;
	dprint(FD_MEM, "dmabuf munmap %p\n", td->orig_buffer);
	munmap(td->orig_buffer, total_mem);
	if (td->mmapfd != -1) {
		close(td->mmapfd);
		td->mmapfd = -1;
	}
	if (td->o.mmapfile) {
		free(td->o.mmapfile);
		td->o.mmapfile = NULL;
	}
}
#endif

#ifdef CONFIG_LINUX_UDMABUF
#include <linux/udmabuf.h>
#include <sys/ioctl.h>

#ifndef MFD_ALLOW_SEALING
#define MFD_ALLOW_SEALING 0x0002U
#endif
#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif
#ifndef F_ADD_SEALS
#define F_ADD_SEALS 1033
#endif
#ifndef F_SEAL_SHRINK
#define F_SEAL_SHRINK 0x0002
#endif

#include <sys/syscall.h>
#ifndef __NR_memfd_create
#if defined(__x86_64__)
#define __NR_memfd_create 319
#elif defined(__i386__)
#define __NR_memfd_create 356
#elif defined(__aarch64__)
#define __NR_memfd_create 279
#elif defined(__arm__)
#define __NR_memfd_create 385
#endif
#endif

static inline int fio_memfd_create(const char *name, unsigned int flags)
{
#ifdef SYS_memfd_create
	return syscall(SYS_memfd_create, name, flags);
#elif defined(__NR_memfd_create)
	return syscall(__NR_memfd_create, name, flags);
#else
	errno = ENOSYS;
	return -1;
#endif
}

static int alloc_mem_udmabuf(struct thread_data *td, size_t total_mem)
{
	const char *udmabuf_path = td->o.mmapfile ? td->o.mmapfile : "/dev/udmabuf";
	int udmabuf_dev_fd;
	int memfd;
	struct udmabuf_create create;
	int ret;

	int udmabuf_fd;

	total_mem = (total_mem + page_mask) & ~page_mask;
	td->mmapfd = -1;

	udmabuf_dev_fd = open(udmabuf_path, O_RDONLY | O_CLOEXEC);
	if (udmabuf_dev_fd < 0) {
		td_verror(td, errno, "open udmabuf device");
		log_err("fio: failed to open udmabuf device %s: %s\n", udmabuf_path, strerror(errno));
		return 1;
	}

	memfd = fio_memfd_create("fio-udmabuf", MFD_ALLOW_SEALING | MFD_CLOEXEC);
	if (memfd < 0) {
		td_verror(td, errno, "memfd_create");
		log_err("fio: memfd_create failed: %s\n", strerror(errno));
		close(udmabuf_dev_fd);
		return 1;
	}

	if (ftruncate(memfd, total_mem) < 0) {
		td_verror(td, errno, "ftruncate memfd");
		log_err("fio: ftruncate memfd failed: %s\n", strerror(errno));
		close(memfd);
		close(udmabuf_dev_fd);
		return 1;
	}

	ret = posix_fallocate(memfd, 0, total_mem);
	if (ret != 0) {
		td_verror(td, ret, "posix_fallocate memfd");
		log_err("fio: posix_fallocate memfd failed: %s\n", strerror(ret));
		close(memfd);
		close(udmabuf_dev_fd);
		return 1;
	}

	if (fcntl(memfd, F_ADD_SEALS, F_SEAL_SHRINK) < 0) {
		td_verror(td, errno, "fcntl seal memfd");
		log_err("fio: sealing memfd failed: %s\n", strerror(errno));
		close(memfd);
		close(udmabuf_dev_fd);
		return 1;
	}

	memset(&create, 0, sizeof(create));
	create.memfd = memfd;
	create.flags = UDMABUF_FLAGS_CLOEXEC;
	create.offset = 0;
	create.size = total_mem;

	udmabuf_fd = ioctl(udmabuf_dev_fd, UDMABUF_CREATE, &create);
	close(udmabuf_dev_fd);

	if (udmabuf_fd < 0) {
		td_verror(td, errno, "ioctl udmabuf create");
		log_err("fio: udmabuf creation failed via %s: %s\n", udmabuf_path, strerror(errno));
		close(memfd);
		return 1;
	}

	/*
	 * Map the backing memfd directly instead of the udmabuf fd.
	 * This gives us a standard shmem VMA (no VM_PFNMAP/VM_IO flags)
	 * which supports page pinning (GUP) and Direct I/O perfectly.
	 */
	td->orig_buffer = mmap(NULL, total_mem, PROT_READ | PROT_WRITE, MAP_SHARED,
				memfd, 0);
	close(memfd);

	dprint(FD_MEM, "udmabuf mmap %llu/%d %p\n", (unsigned long long) total_mem,
						udmabuf_fd, td->orig_buffer);
	if (td->orig_buffer == MAP_FAILED) {
		td_verror(td, errno, "memfd mmap");
		td->orig_buffer = NULL;
		close(udmabuf_fd);
		return 1;
	}

	/* Store the udmabuf fd so it stays open during the run and gets cleaned up later */
	td->mmapfd = udmabuf_fd;

	/*
	 * Pre-fault the pages by writing to them.
	 */
	memset(td->orig_buffer, 0, total_mem);



	return 0;
}

static void free_mem_udmabuf(struct thread_data *td, size_t total_mem)
{
	total_mem = (total_mem + page_mask) & ~page_mask;
	dprint(FD_MEM, "udmabuf munmap %p\n", td->orig_buffer);
	munmap(td->orig_buffer, total_mem);
	if (td->mmapfd != -1) {
		close(td->mmapfd);
		td->mmapfd = -1;
	}
	if (td->o.mmapfile) {
		free(td->o.mmapfile);
		td->o.mmapfile = NULL;
	}
}
#endif

/*
 * Set up the buffer area we need for io.
 */
int allocate_io_mem(struct thread_data *td)
{
	size_t total_mem;
	int ret = 0;

	if (td_ioengine_flagged(td, FIO_NOIO))
		return 0;

	total_mem = td->orig_buffer_size;

	if (td->o.odirect || td->o.mem_align ||
	    td_ioengine_flagged(td, FIO_MEMALIGN)) {
		total_mem += page_mask;
		if (td->o.mem_align && td->o.mem_align > page_size)
			total_mem += td->o.mem_align - page_size;
	}

	dprint(FD_MEM, "Alloc %llu for buffers\n", (unsigned long long) total_mem);

	/*
	 * If the IO engine has hooks to allocate/free memory and the user
	 * doesn't explicitly ask for something else, use those. But fail if the
	 * user asks for something else with an engine that doesn't allow that.
	 */
	if (td->io_ops->iomem_alloc && fio_option_is_set(&td->o, mem_type) &&
	    !td_ioengine_flagged(td, FIO_SKIPPABLE_IOMEM_ALLOC)) {
		log_err("fio: option 'mem/iomem' conflicts with specified IO engine\n");
		ret = 1;
	} else if (td->io_ops->iomem_alloc &&
		   !fio_option_is_set(&td->o, mem_type))
		ret = td->io_ops->iomem_alloc(td, total_mem);
	else if (td->o.mem_type == MEM_MALLOC)
		ret = alloc_mem_malloc(td, total_mem);
	else if (td->o.mem_type == MEM_SHM || td->o.mem_type == MEM_SHMHUGE)
		ret = alloc_mem_shm(td, total_mem);
	else if (td->o.mem_type == MEM_MMAP || td->o.mem_type == MEM_MMAPHUGE ||
		 td->o.mem_type == MEM_MMAPSHARED)
		ret = alloc_mem_mmap(td, total_mem);
	else if (td->o.mem_type == MEM_CUDA_MALLOC)
		ret = alloc_mem_cudamalloc(td, total_mem);
#ifdef CONFIG_LINUX_DMA_HEAP
	else if (td->o.mem_type == MEM_DMABUF)
		ret = alloc_mem_dmabuf(td, total_mem);
#endif
#ifdef CONFIG_LINUX_UDMABUF
	else if (td->o.mem_type == MEM_UDMABUF)
		ret = alloc_mem_udmabuf(td, total_mem);
#endif
	else {
		log_err("fio: bad mem type: %d\n", td->o.mem_type);
		ret = 1;
	}

	if (ret)
		td_verror(td, ENOMEM, "iomem allocation");

	return ret;
}

void free_io_mem(struct thread_data *td)
{
	unsigned int total_mem;

	total_mem = td->orig_buffer_size;
	if (td->o.odirect)
		total_mem += page_mask;

	if (td->io_ops->iomem_alloc && !fio_option_is_set(&td->o, mem_type)) {
		if (td->io_ops->iomem_free)
			td->io_ops->iomem_free(td);
	} else if (td->o.mem_type == MEM_MALLOC)
		free_mem_malloc(td);
	else if (td->o.mem_type == MEM_SHM || td->o.mem_type == MEM_SHMHUGE)
		free_mem_shm(td);
	else if (td->o.mem_type == MEM_MMAP || td->o.mem_type == MEM_MMAPHUGE ||
		 td->o.mem_type == MEM_MMAPSHARED)
		free_mem_mmap(td, total_mem);
	else if (td->o.mem_type == MEM_CUDA_MALLOC)
		free_mem_cudamalloc(td);
#ifdef CONFIG_LINUX_DMA_HEAP
	else if (td->o.mem_type == MEM_DMABUF)
		free_mem_dmabuf(td, total_mem);
#endif
#ifdef CONFIG_LINUX_UDMABUF
	else if (td->o.mem_type == MEM_UDMABUF)
		free_mem_udmabuf(td, total_mem);
#endif
	else
		log_err("Bad memory type %u\n", td->o.mem_type);

	td->orig_buffer = NULL;
	td->orig_buffer_size = 0;
}
