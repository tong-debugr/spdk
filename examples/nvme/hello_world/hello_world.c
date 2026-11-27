/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (C) 2016 Intel Corporation.
 *   All rights reserved.
 */

#include "spdk/config.h"
#include "spdk/stdinc.h"

#include "spdk/nvme.h"
#include "spdk_internal/nvme_util.h"
#include "spdk/vmd.h"
#include "spdk/nvme_zns.h"
#include "spdk/env.h"
#include "spdk/string.h"
#include "spdk/log.h"

#define DATA_BUFFER_STRING "Hello world!"

struct ctrlr_entry {
	struct spdk_nvme_ctrlr		*ctrlr;
	TAILQ_ENTRY(ctrlr_entry)	link;
	char				name[1024];
};

// struct ns_entry 是 hello_world.c 给每个已发现的 NVMe namespace 保存的一条记录。
// 它让程序遍历 namespace 时，能同时找到该 namespace、它所属的控制器，以及本次读写使用的队列
struct ns_entry {
	struct spdk_nvme_ctrlr	*ctrlr;    // 指向 namespace 所属的 NVMe 控制器。示例用它申请 I/O 队列对。
	struct spdk_nvme_ns	*ns;           // 指向要读写的 namespace。提交 Write 或 Read 时传入它，指定 读写哪个 namespace。
	TAILQ_ENTRY(ns_entry)	link;      // TAILQ_ENTRY 定义的链表字段，用来把这条记录串进 g_namespaces，供 TAILQ_FOREACH 遍历。
	struct spdk_nvme_qpair	*qpair;    // 指向本次使用的 I/O 队列对。
};

static TAILQ_HEAD(, ctrlr_entry) g_controllers = TAILQ_HEAD_INITIALIZER(g_controllers);
static TAILQ_HEAD(, ns_entry) g_namespaces = TAILQ_HEAD_INITIALIZER(g_namespaces);
static struct spdk_nvme_transport_id g_trid = {};

static bool g_vmd = false;

static void
register_ns(struct spdk_nvme_ctrlr *ctrlr, struct spdk_nvme_ns *ns)
{
	struct ns_entry *entry;

	if (!spdk_nvme_ns_is_active(ns)) {
		return;
	}

	entry = malloc(sizeof(struct ns_entry));
	if (entry == NULL) {
		perror("ns_entry malloc");
		exit(1);
	}

	entry->ctrlr = ctrlr;
	entry->ns = ns;
	TAILQ_INSERT_TAIL(&g_namespaces, entry, link);

	printf("  Namespace ID: %d size: %juGB\n", spdk_nvme_ns_get_id(ns),
	       spdk_nvme_ns_get_size(ns) / 1000000000);
}

// struct hello_world_sequence 保存的是一次「写入 → 读回」操作的上下文
struct hello_world_sequence {
	struct ns_entry	*ns_entry;      // 指向这次读写的目标记录
	char		*buf;               // 指向这次读写使用的缓冲区
	unsigned        using_cmb_io;   // 指示这次读写使用的是控制器内存缓冲区还是主机内存缓冲区
	int		is_completed;           // 指示这次读写是否完成。0 表示未完成，1 表示成功完成，2 表示失败。
};

static void
read_complete(void *arg, const struct spdk_nvme_cpl *completion)
{
	struct hello_world_sequence *sequence = arg;

	/* Assume the I/O was successful */
	sequence->is_completed = 1;
	/* See if an error occurred. If so, display information
	 * about it, and set completion value so that I/O
	 * caller is aware that an error occurred.
	 */
	if (spdk_nvme_cpl_is_error(completion)) {
		spdk_nvme_qpair_print_completion_ext(sequence->ns_entry->qpair, completion,
						     SPDK_NVME_OPC_READ);
		fprintf(stderr, "I/O error status: %s\n",
			spdk_nvme_cpl_get_status_string_ext(&completion->status, SPDK_NVME_OPC_READ));
		fprintf(stderr, "Read I/O failed, aborting run\n");
		sequence->is_completed = 2;
		exit(1);
	}

	if (strcmp(sequence->buf, DATA_BUFFER_STRING)) {
		fprintf(stderr, "Read data doesn't match write data\n");
		exit(1);
	}

	/*
	 * The read I/O has completed.  Print the contents of the
	 *  buffer, free the buffer, then mark the sequence as
	 *  completed.  This will trigger the hello_world() function
	 *  to exit its polling loop.
	 */
	printf("%s\n", sequence->buf);
	spdk_free(sequence->buf);
}

static void
write_complete(void *arg, const struct spdk_nvme_cpl *completion)
{
	struct hello_world_sequence	*sequence = arg;
	struct ns_entry			*ns_entry = sequence->ns_entry;
	int				rc;

	/* See if an error occurred. If so, display information
	 * about it, and set completion value so that I/O
	 * caller is aware that an error occurred.
	 */
	if (spdk_nvme_cpl_is_error(completion)) {
		spdk_nvme_qpair_print_completion_ext(sequence->ns_entry->qpair, completion,
						     SPDK_NVME_OPC_WRITE);
		fprintf(stderr, "I/O error status: %s\n",
			spdk_nvme_cpl_get_status_string_ext(&completion->status, SPDK_NVME_OPC_WRITE));
		fprintf(stderr, "Write I/O failed, aborting run\n");
		sequence->is_completed = 2;
		exit(1);
	}
	/*
	 * The write I/O has completed.  Free the buffer associated with
	 *  the write I/O and allocate a new zeroed buffer for reading
	 *  the data back from the NVMe namespace.
	 */
	if (sequence->using_cmb_io) {
		spdk_nvme_ctrlr_unmap_cmb(ns_entry->ctrlr);
	} else {
		spdk_free(sequence->buf);
	}
	sequence->buf = spdk_zmalloc(0x1000, 0x1000, NULL, SPDK_ENV_NUMA_ID_ANY, SPDK_MALLOC_DMA);

	rc = spdk_nvme_ns_cmd_read(ns_entry->ns, ns_entry->qpair, sequence->buf,
				   0, /* LBA start */
				   1, /* number of LBAs */
				   read_complete, (void *)sequence, 0);
	if (rc != 0) {
		fprintf(stderr, "starting read I/O failed\n");
		exit(1);
	}
}

static void
reset_zone_complete(void *arg, const struct spdk_nvme_cpl *completion)
{
	struct hello_world_sequence *sequence = arg;

	/* Assume the I/O was successful */
	sequence->is_completed = 1;
	/* See if an error occurred. If so, display information
	 * about it, and set completion value so that I/O
	 * caller is aware that an error occurred.
	 */
	if (spdk_nvme_cpl_is_error(completion)) {
		spdk_nvme_qpair_print_completion_ext(sequence->ns_entry->qpair, completion,
						     SPDK_NVME_OPC_ZONE_MGMT_SEND);
		fprintf(stderr, "I/O error status: %s\n",
			spdk_nvme_cpl_get_status_string_ext(&completion->status,
					SPDK_NVME_OPC_ZONE_MGMT_SEND));
		fprintf(stderr, "Reset zone I/O failed, aborting run\n");
		sequence->is_completed = 2;
		exit(1);
	}
}

static void
reset_zone_and_wait_for_completion(struct hello_world_sequence *sequence)
{
	if (spdk_nvme_zns_reset_zone(sequence->ns_entry->ns, sequence->ns_entry->qpair,
				     0, /* starting LBA of the zone to reset */
				     false, /* don't reset all zones */
				     reset_zone_complete,
				     sequence)) {
		fprintf(stderr, "starting reset zone I/O failed\n");
		exit(1);
	}
	while (!sequence->is_completed) {
		spdk_nvme_qpair_process_completions(sequence->ns_entry->qpair, 0);
	}
	sequence->is_completed = 0;
}

// hello_world() 函数是 hello_world 示例的核心函数，它会遍历所有已发现的 namespace，向每个 namespace 写入一个逻辑块，然后再读回这个逻辑块，最后打印出读回的数据。
static void
hello_world(void)
{
	struct ns_entry			*ns_entry;      // 遍历 g_namespaces 的当前节点
	struct hello_world_sequence	sequence;   // 本轮异步 写->读 流程的上下文（靠本轮末尾轮询保证生命周期）
	int				rc;                     // I/O 提交返回码
	size_t				sz;                 // 接收 CMB 映射出来的缓冲区大小

	// 从 g_namespaces 链表的第一个节点开始，每轮让 ns_entry 指向当前节点，再沿着 link 找下一个节点
	// 在进入 hello_world() 之前，main() 已经调用了 spdk_nvme_probe()：
	// 完成了设备发现、建立 Admin Queue（NVMe-oF 下就是连上 Target 并对 QID=0 发 Fabrics Connect），并通过 Identify 命令查出了控制器下的所有有效 namespace
	// 每发现一个控制器，就会回调 attach_cb()，把每个活跃的 (ctrlr, ns) 封装成 ns_entry 挂到 g_namespaces 这个双向链表（TAILQ）上。
	// 所以走到这里时：Admin 通道已通，但还没有任何 I/O 队列
	TAILQ_FOREACH(ns_entry, &g_namespaces, link) {

		/* SPDK 为什么比传统内核路径更快：
		 *  1. Qpair 归属于 Controller，而不是 Namespace:
		 *  NSID 是填在每条 NVMe 命令里的字段，而不是绑死在队列上的，所以同一个 Controller 上的任意 I/O qpair 都能访问它下面的所有 Namespace。
		 *  hello_world 这里为了代码简单，给每个 ns_entry 都申请了一个 qpair；生产环境千万别这么写——如果一个盘有几十个 namespace，按 namespace 建队列会迅速耗尽控制器队列数上限。
		 *  正确做法是“每个工作线程（CPU 核）在每个 Controller 上只建 1 个 qpair”，该线程访问此控制器的多个 namespace 复用同一个 qpair。
		 *  2. 完全无锁（Lockless）的线程绑定约束:
		 *  SPDK 驱动在 qpair 的 I/O 路径上不加任何锁（mutex/spinlock）。
         *  代价是把约束交给了调用方：同一个 qpair 的提交（submit）和收割完成（process_completions）必须严格由同一个线程执行（Share-Nothing 模型）。
         *  对比 Linux 内核 NVMe/TCP（多核提交可能竞争 send_mutex、req_list 或跨核唤醒 io_work），SPDK 靠“1 线程独占 1 qpair + 轮询”直接消除了锁竞争、中断开销和跨核 Cache 抖动。
		 */
		// 向当前 namespace 所属的控制器申请一个 I/O 队列对，供后面的读写使用
		// NVMe/PCIe 在大页内存分配 SQ/CQ 环形缓冲区，通过 Admin Queue 发 Create I/O CQ 和 Create I/O SQ 命令注册给 SSD
		// NVMe/TCP 新建一条独立的 TCP 连接 → 执行 ICReq / ICResp 握手（协商 Digest、MAXH2CDATA 等）→ 发送 Fabrics Connect 绑定为新的 I/O QID
		// NVMe/RDMA 创建 RDMA QP（Queue Pair）并建链 → 发送 Fabrics Connect 绑定为 I/O QID
		// 是开销很大的慢路径操作
		 ns_entry->qpair = spdk_nvme_ctrlr_alloc_io_qpair(ns_entry->ctrlr,  // 从哪个控制器申请
			                                              NULL,             // 使用默认队列配置 (性能调优调整多)
			                                              0);               // 自定义配置的大小，这里为 0
		if (ns_entry->qpair == NULL) {
			printf("ERROR: spdk_nvme_ctrlr_alloc_io_qpair() failed\n");
			return;
		}

		/*
		 * 本段做两件事：
		 * 1. 为接下来的 Write I/O 准备一块 4KB 写缓冲区（sequence.buf）：
		 *    优先映射控制器自带的 CMB，不支持或空间不足则回退到主机侧 DMA 大页内存。
		 *    （Read I/O 的缓冲区会在 write_complete() 释放本块内存后单独重新分配）
		 * 2. 初始化异步 I/O 上下文 sequence，供后续回调与轮询使用。
		 */
		// 优先尝试映射 CMB（Controller Memory Buffer，NVMe PCIe 可选特性：
		// 将控制器板载 DRAM 通过 PCIe BAR 暴露给主机直接读写）
		// using_cmb_io 用于记录内存来源，供 write_complete() 选择 unmap_cmb 或 spdk_free 释放
		sequence.using_cmb_io = 1;
		// sequence.buf 只用于 Write，不用于 Read
		sequence.buf = spdk_nvme_ctrlr_map_cmb(ns_entry->ctrlr, &sz);  // 返回映射后的虚拟地址，并通过 &sz 输出可用的字节大小
		// 当控制器不支持 CMB（NULL） 绝大多数消费级/普通企业级 SSD 没开 CMB 或 使用的是 NVMe-oF（TCP/RDMA）而非本地 PCIe
		if (sequence.buf == NULL || sz < 0x1000) {
			sequence.using_cmb_io = 0;
			// 关闭 using_cmb_io 标志，改用 spdk_zmalloc() 从主机大页（Hugepages）中分配一块 DMA 内存
			/*各参数含义：
			 * size        0x1000: 分配的内存大小（4KB）并清零
			 * align       0x1000: 按 4KB 对齐
			 * phys_addr   NULL: unused (必须为 NULL)
			 * socket_id   SPDK_ENV_NUMA_ID_ANY: 允许从任意 NUMA 节点分配
			 * flags       SPDK_MALLOC_DMA: 分配可用于硬件 DMA 的内存
			 */
			sequence.buf = spdk_zmalloc(0x1000, 0x1000, NULL, SPDK_ENV_NUMA_ID_ANY, SPDK_MALLOC_DMA);
		}
		if (sequence.buf == NULL) {
			printf("ERROR: write buffer allocation failed\n");
			return;
		}
		if (sequence.using_cmb_io) {
			printf("INFO: using controller memory buffer for IO\n");
		} else {
			printf("INFO: using host memory buffer for IO\n");
		}
		// 初始化异步上下文（SPDK 采用全异步提交 + 轮询完成）
		sequence.is_completed = 0;      // 0: 未完成；read_complete() 中置 1 表示整套 写->读 结束，置 2 表示出错
		sequence.ns_entry = ns_entry;   // 绑定当前 namespace 节点，供回调获取 ns/ctrlr/qpair

		//如果当前连上的是一块 ZNS（Zoned Namespaces） 盘，而不是普通的随机读写 NVMe 盘，就必须在往 LBA 0 写数据之前，先把第一个 Zone（Zone 0）重置掉
		if (spdk_nvme_ns_get_csi(ns_entry->ns) == SPDK_NVME_CSI_ZNS) {
			reset_zone_and_wait_for_completion(&sequence);
		}

		// 把测试字符串（默认是 "Hello world!\n"）写进前面准备好的 4KB 缓冲区 sequence.buf
		snprintf(sequence.buf, 0x1000, "%s", DATA_BUFFER_STRING);

		/*
		 * Write the data buffer to LBA 0 of this namespace.  "write_complete" and
		 *  "&sequence" are specified as the completion callback function and
		 *  argument respectively.  write_complete() will be called with the
		 *  value of &sequence as a parameter when the write I/O is completed.
		 *  This allows users to potentially specify different completion
		 *  callback routines for each I/O, as well as pass a unique handle
		 *  as an argument so the application knows which I/O has completed.
		 *
		 * Note that the SPDK NVMe driver will only check for completions
		 *  when the application calls spdk_nvme_qpair_process_completions().
		 *  It is the responsibility of the application to trigger the polling
		 *  process.
		 */
		// 写 LBA 0 的一个逻辑块，同时传入回调 write_complete
		rc = spdk_nvme_ns_cmd_write(ns_entry->ns, ns_entry->qpair, sequence.buf,
					    0, /* LBA start */
					    1, /* number of LBAs */
					    write_complete, &sequence, 0);
		if (rc != 0) {
			fprintf(stderr, "starting write I/O failed\n");
			exit(1);
		}

		/*
		 * Poll for completions.  0 here means process all available completions.
		 *  In certain usage models, the caller may specify a positive integer
		 *  instead of 0 to signify the maximum number of completions it should
		 *  process.  This function will never block - if there are no
		 *  completions pending on the specified qpair, it will return immediately.
		 *
		 * When the write I/O completes, write_complete() will submit a new I/O
		 *  to read LBA 0 into a separate buffer, specifying read_complete() as its
		 *  completion routine.  When the read I/O completes, read_complete() will
		 *  print the buffer contents and set sequence.is_completed = 1.  That will
		 *  break this loop and then exit the program.
		 */

		// 轮询等待写入完成 回调检查 NVMe 完成状态，然后提交读请求
		while (!sequence.is_completed) {
			spdk_nvme_qpair_process_completions(ns_entry->qpair, 0);
		}

		/*
		 * Free the I/O qpair.  This typically is done when an application exits.
		 *  But SPDK does support freeing and then reallocating qpairs during
		 *  operation.  It is the responsibility of the caller to ensure all
		 *  pending I/O are completed before trying to free the qpair.
		 */
		spdk_nvme_ctrlr_free_io_qpair(ns_entry->qpair);
	}
}

static bool
probe_cb(void *cb_ctx, const struct spdk_nvme_transport_id *trid,
	 struct spdk_nvme_ctrlr_opts *opts)
{
	printf("Attaching to %s\n", trid->traddr);

	return true;
}

static void
attach_cb(void *cb_ctx, const struct spdk_nvme_transport_id *trid,
	  struct spdk_nvme_ctrlr *ctrlr, const struct spdk_nvme_ctrlr_opts *opts)
{
	int nsid;
	struct ctrlr_entry *entry;
	struct spdk_nvme_ns *ns;
	const struct spdk_nvme_ctrlr_data *cdata;

	entry = malloc(sizeof(struct ctrlr_entry));
	if (entry == NULL) {
		perror("ctrlr_entry malloc");
		exit(1);
	}

	printf("Attached to %s\n", trid->traddr);

	/*
	 * spdk_nvme_ctrlr is the logical abstraction in SPDK for an NVMe
	 *  controller.  During initialization, the IDENTIFY data for the
	 *  controller is read using an NVMe admin command, and that data
	 *  can be retrieved using spdk_nvme_ctrlr_get_data() to get
	 *  detailed information on the controller.  Refer to the NVMe
	 *  specification for more details on IDENTIFY for NVMe controllers.
	 */
	cdata = spdk_nvme_ctrlr_get_data(ctrlr);

	snprintf(entry->name, sizeof(entry->name), "%-20.20s (%-20.20s)", cdata->mn, cdata->sn);

	entry->ctrlr = ctrlr;
	TAILQ_INSERT_TAIL(&g_controllers, entry, link);

	/*
	 * Each controller has one or more namespaces.  An NVMe namespace is basically
	 *  equivalent to a SCSI LUN.  The controller's IDENTIFY data tells us how
	 *  many namespaces exist on the controller.  For Intel(R) P3X00 controllers,
	 *  it will just be one namespace.
	 *
	 * Note that in NVMe, namespace IDs start at 1, not 0.
	 */
	for (nsid = spdk_nvme_ctrlr_get_first_active_ns(ctrlr); nsid != 0;
	     nsid = spdk_nvme_ctrlr_get_next_active_ns(ctrlr, nsid)) {
		ns = spdk_nvme_ctrlr_get_ns(ctrlr, nsid);
		if (ns == NULL) {
			continue;
		}
		register_ns(ctrlr, ns);
	}
}

static void
cleanup(void)
{
	struct ns_entry *ns_entry, *tmp_ns_entry;
	struct ctrlr_entry *ctrlr_entry, *tmp_ctrlr_entry;
	struct spdk_nvme_detach_ctx *detach_ctx = NULL;

	TAILQ_FOREACH_SAFE(ns_entry, &g_namespaces, link, tmp_ns_entry) {
		TAILQ_REMOVE(&g_namespaces, ns_entry, link);
		free(ns_entry);
	}

	TAILQ_FOREACH_SAFE(ctrlr_entry, &g_controllers, link, tmp_ctrlr_entry) {
		TAILQ_REMOVE(&g_controllers, ctrlr_entry, link);
		spdk_nvme_detach_async(ctrlr_entry->ctrlr, &detach_ctx);
		free(ctrlr_entry);
	}

	if (detach_ctx) {
		spdk_nvme_detach_poll(detach_ctx);
	}
}

static void
usage(const char *program_name)
{
	printf("%s [options]", program_name);
	printf("\n");
	printf("options:\n");
	printf("\t-d, --hugemem-size <MB>     DPDK huge memory size in MB\n");
	printf("\t-g, --mem-single-seg        use single file descriptor for DPDK memory segments\n");
	printf("\t-i, --shmem-grp-id <id>     shared memory group ID\n");
	spdk_nvme_transport_id_usage(stdout, 0);
	printf("\t-V, --enable-vmd            enable VMD enumeration\n");
	spdk_log_usage(stdout, "\t-L");
	printf("\t-h, --help                  show this usage\n");
	printf("\t--iova-mode <mode>          specify DPDK IOVA mode: va|pa\n");
}

#define HELLO_GETOPT_SHORT "d:ghi:r:L:V"

static const struct option g_hello_cmdline_opts[] = {
#define HELLO_HUGEMEM_SIZE	'd'
	{"hugemem-size", required_argument, NULL, HELLO_HUGEMEM_SIZE},
#define HELLO_MEM_SINGLE_SEG	'g'
	{"mem-single-seg", no_argument, NULL, HELLO_MEM_SINGLE_SEG},
#define HELLO_HELP		'h'
	{"help", no_argument, NULL, HELLO_HELP},
#define HELLO_SHMEM_GROUP_ID	'i'
	{"shmem-grp-id", required_argument, NULL, HELLO_SHMEM_GROUP_ID},
#define HELLO_TRANSPORT		'r'
	{"transport", required_argument, NULL, HELLO_TRANSPORT},
#define HELLO_LOG_FLAG		'L'
	{"logflag", required_argument, NULL, HELLO_LOG_FLAG},
#define HELLO_ENABLE_VMD	'V'
	{"enable-vmd", no_argument, NULL, HELLO_ENABLE_VMD},
#define HELLO_IOVA_MODE		256
	{"iova-mode", required_argument, NULL, HELLO_IOVA_MODE},
	{0, 0, 0, 0}
};

static int
parse_args(int argc, char **argv, struct spdk_env_opts *env_opts)
{
	int op, long_idx, rc;

	spdk_nvme_trid_populate_transport(&g_trid, SPDK_NVME_TRANSPORT_PCIE);
	snprintf(g_trid.subnqn, sizeof(g_trid.subnqn), "%s", SPDK_NVMF_DISCOVERY_NQN);

	while ((op = getopt_long(argc, argv, HELLO_GETOPT_SHORT, g_hello_cmdline_opts, &long_idx)) != -1) {
		switch (op) {
		case HELLO_ENABLE_VMD:
#ifndef SPDK_CONFIG_VMD
			fprintf(stderr, "%s -V requires CONFIG_VMD=y\n", argv[0]);
			usage(argv[0]);
			g_vmd = false;
			return 1;
#else
			g_vmd = true;
#endif
			break;
		case HELLO_SHMEM_GROUP_ID:
			env_opts->shm_id = spdk_strtol(optarg, 10);
			if (env_opts->shm_id < 0) {
				fprintf(stderr, "Invalid shared memory ID\n");
				return env_opts->shm_id;
			}
			break;
		case HELLO_MEM_SINGLE_SEG:
			env_opts->hugepage_single_segments = true;
			break;
		case HELLO_TRANSPORT:
			if (spdk_nvme_transport_id_parse(&g_trid, optarg) != 0) {
				fprintf(stderr, "Error parsing transport address\n");
				return 1;
			}
			break;
		case HELLO_HUGEMEM_SIZE:
			env_opts->mem_size = spdk_strtol(optarg, 10);
			if (env_opts->mem_size < 0) {
				fprintf(stderr, "Invalid DPDK memory size\n");
				return env_opts->mem_size;
			}
			break;
		case HELLO_LOG_FLAG:
			rc = spdk_log_set_flag(optarg);
			if (rc < 0) {
				fprintf(stderr, "unknown flag\n");
				usage(argv[0]);
				exit(EXIT_FAILURE);
			}
#ifdef DEBUG
			spdk_log_set_print_level(SPDK_LOG_DEBUG);
#endif
			break;
		case HELLO_HELP:
			usage(argv[0]);
			exit(EXIT_SUCCESS);
		case HELLO_IOVA_MODE:
			env_opts->iova_mode = optarg;
			break;
		default:
			usage(argv[0]);
			return 1;
		}
	}

	return 0;
}

int
main(int argc, char **argv)
{
	int rc;
	struct spdk_env_opts opts;

	/*
	 * SPDK relies on an abstraction around the local environment
	 * named env that handles memory allocation and PCI device operations.
	 * This library must be initialized first.
	 *
	 */
	opts.opts_size = sizeof(opts);
	spdk_env_opts_init(&opts);
	rc = parse_args(argc, argv, &opts);
	if (rc != 0) {
		return rc;
	}

	opts.name = "hello_world";
	if (spdk_env_init(&opts) < 0) {
		fprintf(stderr, "Unable to initialize SPDK env\n");
		return 1;
	}

	printf("Initializing NVMe Controllers\n");
#ifdef SPDK_CONFIG_VMD
	if (g_vmd && spdk_vmd_init()) {
		fprintf(stderr, "Failed to initialize VMD."
			" Some NVMe devices can be unavailable.\n");
	}
#endif
	/*
	 * Start the SPDK NVMe enumeration process.  probe_cb will be called
	 *  for each NVMe controller found, giving our application a choice on
	 *  whether to attach to each controller.  attach_cb will then be
	 *  called for each controller after the SPDK NVMe driver has completed
	 *  initializing the controller we chose to attach.
	 */
	rc = spdk_nvme_probe(&g_trid, NULL, probe_cb, attach_cb, NULL);
	if (rc != 0) {
		fprintf(stderr, "spdk_nvme_probe() failed\n");
		rc = 1;
		goto exit;
	}

	if (TAILQ_EMPTY(&g_controllers)) {
		fprintf(stderr, "no NVMe controllers found\n");
		rc = 1;
		goto exit;
	}

	printf("Initialization complete.\n");
	hello_world();

exit:
	fflush(stdout);
	cleanup();
#ifdef SPDK_CONFIG_VMD
	if (g_vmd) {
		spdk_vmd_fini();
	}
#endif
	spdk_env_fini();
	return rc;
}
