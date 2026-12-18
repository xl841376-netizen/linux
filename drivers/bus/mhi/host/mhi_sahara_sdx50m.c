// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal MHI pipe for SDX55M image loading and EFS sync.
 *
 * This intentionally mirrors the Android downstream mhi_uci style userspace
 * contract more closely than the WWAN port path: a single process owns the
 * SAHARA state machine through /dev/mhi_pipe_2 and the post-AMSS EFS sync
 * session through /dev/mhi_pipe_10.
 */
#include <linux/atomic.h>
#include <linux/bitops.h>
#include <linux/blkdev.h>
#include <linux/crux_esoc.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/firmware.h>
#include <linux/ktime.h>
#include <linux/kstrtox.h>
#include <linux/pci.h>
#include <linux/timekeeping.h>
#include <linux/vmalloc.h>
#include <linux/dma-direction.h>
#include <linux/fs.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/list.h>
#include <linux/mhi.h>
#include <linux/miscdevice.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/uaccess.h>
#include <linux/unaligned.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#define MHI_SAHARA_RX_MTU		0x8000
#define MHI_SAHARA_TX_CHUNK		MHI_SAHARA_RX_MTU
#define MHI_SAHARA_TX_MTU		0x100000
#define MHI_SAHARA_EVENT_POLL_MS	20
#define MHI_SAHARA_TX_POLL_SLEEP_US	1000
#define SAHARA_HELLO_CMD		1
#define SAHARA_HELLO_RESP_CMD		2
#define SAHARA_READ_DATA_CMD		3
#define SAHARA_END_IMAGE_CMD		4
#define SAHARA_DONE_CMD		5
#define SAHARA_DONE_RESP_CMD		6
#define SAHARA_MEMORY_DEBUG_CMD		9
#define SAHARA_MEMORY_READ_CMD		10
#define SAHARA_SWITCH_MODE_CMD		12
#define SAHARA_CMD_EXEC_RESP_CMD	14
#define SAHARA_MEMORY_READ64_CMD	17
#define SAHARA_MODE_COMMAND		3
#define SAHARA_HELLO_RESP_LEN		48
#define SAHARA_DONE_LEN		8
#define SAHARA_RESET_CMD		7
#define SAHARA_CMD_READY_CMD		11
#define SAHARA_READ_DATA64_CMD		18
#define SAHARA_WRITE_DATA_CMD		20

#define SAHARA_MAX_DUMP_ENTRIES		64
#define SAHARA_DUMP_TABLE_MAX		0xd00
#define SAHARA_MAX_IMAGE_SIZE		0x4000000ULL
#define SAHARA_EFS_WRITEBACK_MAX	0x800000

static unsigned int mhi_sahara_restart_after_ul_ms;
module_param_named(restart_after_ul_ms,
		   mhi_sahara_restart_after_ul_ms, uint, 0644);
MODULE_PARM_DESC(restart_after_ul_ms,
		 "Restart SDX55M SBL SAHARA channels after successful UL completion, disabled by default");

static unsigned int mhi_sahara_restart_after_hello_resp_ms;
module_param_named(restart_after_hello_resp_ms,
		   mhi_sahara_restart_after_hello_resp_ms, uint, 0644);
MODULE_PARM_DESC(restart_after_hello_resp_ms,
		 "Override diagnostic restart delay after SAHARA HELLO_RESP UL completions");

static unsigned int mhi_sahara_restart_after_first_hello_resp_ms;
module_param_named(restart_after_first_hello_resp_ms,
		   mhi_sahara_restart_after_first_hello_resp_ms, uint, 0644);
MODULE_PARM_DESC(restart_after_first_hello_resp_ms,
		 "Override diagnostic restart delay after the first SAHARA HELLO_RESP UL completion in an open");

static unsigned int mhi_sahara_restart_after_next_hello_resp_ms;
module_param_named(restart_after_next_hello_resp_ms,
		   mhi_sahara_restart_after_next_hello_resp_ms, uint, 0644);
MODULE_PARM_DESC(restart_after_next_hello_resp_ms,
		 "Override diagnostic restart delay after later SAHARA HELLO_RESP UL completions in an open");

static unsigned int mhi_sahara_restart_after_command_hello_resp_ms;
module_param_named(restart_after_command_hello_resp_ms,
		   mhi_sahara_restart_after_command_hello_resp_ms, uint, 0644);
MODULE_PARM_DESC(restart_after_command_hello_resp_ms,
		 "Override diagnostic restart delay after SAHARA HELLO_RESP mode=3 command-mode completions");

static unsigned int mhi_sahara_restart_after_done_ms;
module_param_named(restart_after_done_ms,
		   mhi_sahara_restart_after_done_ms, uint, 0644);
MODULE_PARM_DESC(restart_after_done_ms,
		 "Override diagnostic restart delay after SAHARA DONE UL completions");

static unsigned int mhi_sahara_restart_after_switch_ms;
module_param_named(restart_after_switch_ms,
		   mhi_sahara_restart_after_switch_ms, uint, 0644);
MODULE_PARM_DESC(restart_after_switch_ms,
		 "Override diagnostic restart delay after SAHARA CMD_SWITCH_MODE UL completions");

static unsigned int mhi_sahara_restart_after_data_ms;
module_param_named(restart_after_data_ms,
		   mhi_sahara_restart_after_data_ms, uint, 0644);
MODULE_PARM_DESC(restart_after_data_ms,
		 "Override diagnostic restart delay after SAHARA image data UL completions");

static bool mhi_sahara_restart_resync_db;
module_param_named(restart_resync_db, mhi_sahara_restart_resync_db, bool, 0644);
MODULE_PARM_DESC(restart_resync_db,
		 "Resync SDX55M SBL SAHARA cached doorbells after diagnostic restart");

static bool mhi_sahara_restart_periodic;
module_param_named(restart_periodic, mhi_sahara_restart_periodic, bool, 0644);
MODULE_PARM_DESC(restart_periodic,
		 "Keep repeating SDX55M SBL SAHARA full channel restarts while idle, disabled by default");

static bool mhi_sahara_restart_control_only;
module_param_named(restart_control_only, mhi_sahara_restart_control_only, bool, 0644);
MODULE_PARM_DESC(restart_control_only,
		 "Only schedule global diagnostic restarts after SAHARA control packets");

static bool mhi_sahara_restart_idle_only;
module_param_named(restart_idle_only, mhi_sahara_restart_idle_only, bool, 0644);
MODULE_PARM_DESC(restart_idle_only,
		 "Only schedule diagnostic restarts if no valid SAHARA DL packet arrived after the UL was queued");

static bool mhi_sahara_cancel_restart_on_hello = true;
module_param_named(cancel_restart_on_hello,
		   mhi_sahara_cancel_restart_on_hello, bool, 0644);
MODULE_PARM_DESC(cancel_restart_on_hello,
		 "Cancel pending diagnostic restarts when a SAHARA HELLO DL packet arrives");

static bool mhi_sahara_cancel_restart_on_done_resp = true;
module_param_named(cancel_restart_on_done_resp,
		   mhi_sahara_cancel_restart_on_done_resp, bool, 0644);
MODULE_PARM_DESC(cancel_restart_on_done_resp,
		 "Cancel pending diagnostic restarts when a SAHARA DONE_RESP DL packet arrives");

static bool mhi_sahara_unprepare_on_close;
module_param_named(unprepare_on_close, mhi_sahara_unprepare_on_close, bool, 0644);
MODULE_PARM_DESC(unprepare_on_close,
		 "Unprepare SAHARA channels on last close instead of keeping the Android-like pipe lifecycle");

static unsigned int mhi_sahara_post_write_poll_ms = 50;
module_param_named(post_write_poll_ms,
		   mhi_sahara_post_write_poll_ms, uint, 0644);
MODULE_PARM_DESC(post_write_poll_ms,
		 "Poll SDX55M SBL event rings after each userspace write until queued TX completions are observed");

/*
 * Kernel-side SAHARA loader and EFS memory-debug parameters restored from the
 * SDX50M module.  Defaults mirror the module shipped with the device.
 */
static bool efs_dump_enable;
module_param(efs_dump_enable, bool, 0644);
MODULE_PARM_DESC(efs_dump_enable,
		 "run SAHARA memory-debug EFS dump (default off: on demand)");

static bool efs_boot_reset;
module_param(efs_boot_reset, bool, 0644);
MODULE_PARM_DESC(efs_boot_reset,
		 "send SAHARA RESET at end of boot EFS session (default off)");

static bool ramdump_enable;
module_param(ramdump_enable, bool, 0644);
MODULE_PARM_DESC(ramdump_enable,
		 "capture SAHARA memory-debug dump as X50 ramdump (default off)");

static uint ramdump_max_mb = 256;
module_param(ramdump_max_mb, uint, 0644);
MODULE_PARM_DESC(ramdump_max_mb,
		 "max total dump size in MiB when ramdump mode is on (default 256)");

static char *ramdump_dir = "/var/lib/mhi-modem/ramdump/";
module_param(ramdump_dir, charp, 0644);
MODULE_PARM_DESC(ramdump_dir, "directory for ramdump files");

static uint ramdump_chunk_kb = 64;
module_param(ramdump_chunk_kb, uint, 0644);
MODULE_PARM_DESC(ramdump_chunk_kb,
		 "ramdump read chunk size in KB (64..4096, default 64)");

static uint ramdump_skip_mb;
module_param(ramdump_skip_mb, uint, 0644);
MODULE_PARM_DESC(ramdump_skip_mb,
		 "skip dump table entries larger than this many MB (0=no filter)");

static uint sahara_rx_kb = 32;
module_param(sahara_rx_kb, uint, 0644);
MODULE_PARM_DESC(sahara_rx_kb,
		 "RX buffer size in KB for the SAHARA channel (4..64, default 32)");

static bool ramdump_region_first = true;
module_param(ramdump_region_first, bool, 0644);
MODULE_PARM_DESC(ramdump_region_first,
		 "read host-requested region before modem's own entries (default 1)");

static bool ramdump_resume = true;
module_param(ramdump_resume, bool, 0644);
MODULE_PARM_DESC(ramdump_resume,
		 "resume an interrupted ramdump session (default on)");

static uint ramdump_resume_window_s = 180;
module_param(ramdump_resume_window_s, uint, 0644);
MODULE_PARM_DESC(ramdump_resume_window_s,
		 "only resume if the previous session is younger than this (s)");

static bool ramdump_reconnect = true;
module_param(ramdump_reconnect, bool, 0644);
MODULE_PARM_DESC(ramdump_reconnect,
		 "after an interrupted dump, ask the link layer to retrain once");

static uint ramdump_reconnect_delay_s = 20;
module_param(ramdump_reconnect_delay_s, uint, 0644);
MODULE_PARM_DESC(ramdump_reconnect_delay_s,
		 "delay before the reconnect attempt (s)");

static char *ramdump_state_path = "/var/lib/mhi-modem/ramdump/ramdump.resume";
module_param(ramdump_state_path, charp, 0644);
MODULE_PARM_DESC(ramdump_state_path,
		 "file holding dump progress across sessions");

static char *ramdump_region;
module_param(ramdump_region, charp, 0644);
MODULE_PARM_DESC(ramdump_region,
		 "extra region to read during dump session, \"0xADDR:0xLEN\"");

static char *sim_root = "/var/lib/mhi-modem/sim";
module_param(sim_root, charp, 0644);
MODULE_PARM_DESC(sim_root,
		 "dir with stand-in images that override /lib/firmware and partitions (default on)");

static char *efs_dump_dirs = "/var/lib/x50-efs:/var/lib/x50-efs/valid:/var/lib/mhi-modem/efs";
module_param(efs_dump_dirs, charp, 0644);
MODULE_PARM_DESC(efs_dump_dirs,
		 "colon-separated dirs holding responder-produced efsN.bin dumps (checked in order)");

static uint efs_wait_ms = 30000;
module_param(efs_wait_ms, uint, 0644);
MODULE_PARM_DESC(efs_wait_ms,
		 "max time (ms) to wait for UFS/var mount + responder EFS dumps before falling back (default 30000)");

static uint ufs_wait_ms = 120000;
module_param(ufs_wait_ms, uint, 0644);
MODULE_PARM_DESC(ufs_wait_ms,
		 "max time (ms) to wait for UFS/var readiness before feeding any image (default 120000)");

static bool sahara_nudge_enable = true;
module_param_named(nudge_enable, sahara_nudge_enable, bool, 0644);
MODULE_PARM_DESC(nudge_enable,
		 "re-kick SAHARA doorbells while waiting for HELLO in SBL (default on)");

static bool efs_takeover;
module_param(efs_takeover, bool, 0644);
MODULE_PARM_DESC(efs_takeover,
		 "kernel-side EFS mem-debug dump (default off: userspace responder owns pipe_10)");

static bool sahara_kernel_fw = true;
module_param(sahara_kernel_fw, bool, 0644);
MODULE_PARM_DESC(sahara_kernel_fw,
		 "download SAHARA firmware images from the kernel (default on)");

enum sahara_dump_state {
	SAHARA_DUMP_IDLE,
	SAHARA_DUMP_WAITING_TABLE,
	SAHARA_DUMP_WAITING_REGION,
};

struct sahara_dump_table_entry {
	__le32 save_pref;
	__le32 addr;
	__le32 length;
	u8 desc[20];
	u8 filename[20];
};

struct sahara_packet {
	__le32 cmd;
	__le32 length;
	union {
		struct {
			__le32 version;
			__le32 version_compat;
			__le32 max_length;
			__le32 mode;
		} hello;
		struct {
			__le32 version;
			__le32 version_compat;
			__le32 status;
			__le32 mode;
		} hello_resp;
		struct {
			__le32 image;
			__le32 offset;
			__le32 length;
		} read_data;
		struct {
			__le64 image;
			__le64 offset;
			__le64 length;
		} read_data64;
		struct {
			__le32 image;
			__le32 status;
		} end_of_image;
		struct {
			__le32 mem_table_addr;
			__le32 mem_table_len;
		} memory_debug;
		struct {
			__le32 addr;
			__le32 size;
		} memory_read;
	};
};

enum sahara_dl_state {
	SAHARA_DL_LOADING,
	SAHARA_DL_SWITCHING,
	SAHARA_DL_DONE,
};

static const char *sahara_dl_state_name(enum sahara_dl_state state)
{
	switch (state) {
	case SAHARA_DL_LOADING:
		return "loading";
	case SAHARA_DL_SWITCHING:
		return "switching";
	case SAHARA_DL_DONE:
		return "done";
	default:
		return "unknown";
	}
}

struct sahara_context {
	struct sahara_packet *tx[9];
	struct sahara_packet *rx;
	struct work_struct fw_work;
	struct delayed_work retry_work;
	struct mhi_device *mhi_dev;
	const char * const *image_table;
	u32 table_size;
	u32 active_image_id;
	const struct firmware *firmware;
	bool raw_source;
	bool pending_64bit;
	u32 pending_image;
	u32 pending_offset;
	u32 pending_len;
	u32 retry_count;
	u32 xfer_offset;
	u32 xfer_remaining;
	int xfer_bufs_pending;
	bool is_efs;
	bool is_bl;
	bool is_dump_mode;
	enum sahara_dump_state dump_state;
	struct sahara_dump_table_entry dump_entries[SAHARA_MAX_DUMP_ENTRIES];
	u32 dump_num_entries;
	u32 dump_cur_entry;
	u32 dump_region_received;
	u32 rx_size;
	u32 dump_chunks;
	u32 dump_partial_bytes;
	u32 dump_flush_len;
	bool dump_primed;
	bool dump_flush_keep;
	u32 dump_done[SAHARA_MAX_DUMP_ENTRIES];
	u32 dump_sess[SAHARA_MAX_DUMP_ENTRIES];
	u32 dump_written[SAHARA_MAX_DUMP_ENTRIES];
	bool dump_resume_pending;
	bool dump_file_created;
	bool dump_interrupted;
	u32 dump_tab_addr;
	u32 dump_tab_len;
	struct delayed_work dump_recover_work;
	u32 last_rx_len;
	bool write_pending;
	u32 write_image;
	u32 write_offset;
	u32 write_received;
	u32 write_total;
	u8 *write_buf;
	char write_path[80];
	u8 *dump_buf;
	u32 dump_buf_size;
	u32 dump_buf_offset;
	u32 dump_file_counter;
	struct delayed_work dump_flush_work;
	char dump_path[64];
	bool dump_flush_pending;
	u32 dump_flush_tries;
	struct delayed_work poll_work;
	int poll_count;
	u32 amss_wait_count;
	bool fw_session_done;
	enum sahara_dl_state dl_state;
	unsigned long last_rx_jiffies;
	int nudge_count;
	bool rescue_started;
	struct work_struct rescue_work;
	enum mhi_ee_type last_ee;
};

enum mhi_sahara_flags {
	MHI_SAHARA_OPEN,
	MHI_SAHARA_PREPARED,
	MHI_SAHARA_RX_REFILL,
	MHI_SAHARA_REMOVING,
	MHI_SAHARA_KERNEL,
	MHI_SAHARA_USER_OWNED,
};

struct mhi_sahara_buf {
	struct list_head node;
	size_t len;
	size_t pos;
	bool restart_after_completion;
	unsigned int restart_delay_ms;
	u32 cmd;
	unsigned int rx_seq;
	u8 data[];
};

struct mhi_sahara_dev {
	struct mhi_device *mhi_dev;
	struct miscdevice miscdev;
	bool is_sahara;

	unsigned long flags;
	/* Protects open, prepare, restart, and remove state transitions. */
	struct mutex state_lock;
	/* Serializes userspace reads against ready-queue purges. */
	struct mutex read_lock;
	/* Serializes userspace writes and MHI TX queue-full waiting. */
	struct mutex tx_lock;

	/* Protects rx_ready, rx_ready_count, and rx_budget. */
	spinlock_t rx_lock;
	struct list_head rx_ready;
	unsigned int rx_ready_count;
	unsigned int rx_budget;
	size_t raw_rx_remaining;
	atomic_t rx_seq;
	atomic_t tx_seq;
	unsigned int hello_resp_count;
	wait_queue_head_t read_wq;
	wait_queue_head_t write_wq;

	struct work_struct rx_refill;
	struct delayed_work event_poll;
	struct delayed_work sahara_restart;

	struct sahara_context ctx;
};

static struct mhi_sahara_dev *mhi_sahara_dump_dev;
static DEFINE_MUTEX(mhi_sahara_dump_lock);

static atomic_t crux_sahara_hello_cnt = ATOMIC_INIT(0);
static atomic_t crux_sahara_img_req_cnt = ATOMIC_INIT(0);
static atomic_t crux_sahara_fw_done_cnt = ATOMIC_INIT(0);

static bool sahara_rescue_mode;
static bool sahara_ufs_gate_done;
static int sahara_find_err_logged;

static const char * const sdx50m_image_table[] = {
	[6]  = "qcom/sdx50m/apps.mbn",
	[8]  = "qcom/sdx50m/qdsp6sw.mbn",
	[9]  = "/dev/disk/by-partlabel/mdmddr",
	[16] = "/dev/disk/by-partlabel/mdm1m9kefs1",
	[17] = "/dev/disk/by-partlabel/mdm1m9kefs2",
	[20] = "/dev/disk/by-partlabel/mdm1m9kefs3",
	[21] = "qcom/sdx50m/sbl1.mbn",
	[23] = "qcom/sdx50m/rpm.mbn",
	[25] = "qcom/sdx50m/tz.mbn",
	[29] = "qcom/sdx50m/acdb.mbn",
	[31] = "qcom/sdx50m/mba.mbn",
	[34] = "/dev/disk/by-partlabel/mdmddr",
};

int crux_sahara_hello_count(void)
{
	return atomic_read(&crux_sahara_hello_cnt);
}
EXPORT_SYMBOL_GPL(crux_sahara_hello_count);

int crux_sahara_img_req_count(void)
{
	return atomic_read(&crux_sahara_img_req_cnt);
}
EXPORT_SYMBOL_GPL(crux_sahara_img_req_count);

int crux_sahara_fw_done_count(void)
{
	return atomic_read(&crux_sahara_fw_done_cnt);
}
EXPORT_SYMBOL_GPL(crux_sahara_fw_done_count);

static void sahara_processing(struct work_struct *work);
static void sahara_retry_worker(struct work_struct *work);
static void sahara_poll_events(struct work_struct *work);
static void sahara_dump_flush_work(struct work_struct *work);
static void sahara_dump_recover_work(struct work_struct *work);
static void sahara_rescue_worker(struct work_struct *work);
static void sahara_start_region_read(struct sahara_context *context);
static int sahara_send_memory_read(struct sahara_context *context, u32 addr, u32 size);
static void sahara_kernel_dl_xfer_cb(struct mhi_sahara_dev *sahara,
				     struct mhi_result *result);
static void sahara_kernel_ul_xfer_cb(struct mhi_sahara_dev *sahara,
				     struct mhi_result *result);
static void mhi_sahara_kernel_stop(struct mhi_sahara_dev *sahara);
static int mhi_sahara_kernel_start(struct mhi_sahara_dev *sahara);

static void mhi_sahara_refill_work(struct work_struct *work);

static bool mhi_sahara_tx_done(struct mhi_sahara_dev *sahara,
			       unsigned int target_seq)
{
	return (int)(atomic_read(&sahara->tx_seq) - target_seq) >= 0;
}

static struct mhi_sahara_buf *mhi_sahara_buf_from_data(void *data)
{
	return (struct mhi_sahara_buf *)((u8 *)data -
					offsetof(struct mhi_sahara_buf, data));
}

static const char *mhi_sdx55m_pipe_name(struct mhi_device *mhi_dev)
{
	if (!mhi_dev->name)
		return NULL;
	if (!strcmp(mhi_dev->name, "SAHARA"))
		return "mhi_pipe_2";
	if (!strcmp(mhi_dev->name, "EFS"))
		return "mhi_pipe_10";

	return NULL;
}

static bool mhi_sahara_is_sdx55m(struct mhi_sahara_dev *sahara)
{
	struct mhi_controller *cntrl = sahara->mhi_dev->mhi_cntrl;

	return cntrl->name && (!strcmp(cntrl->name, "qcom-sdx55m") || !strcmp(cntrl->name, "qcom-sdx50m")) &&
	       mhi_sdx55m_pipe_name(sahara->mhi_dev);
}

static bool mhi_sahara_rx_valid(const struct mhi_sahara_buf *buf, size_t len)
{
	u32 cmd, pkt_len;

	if (len < 8)
		return false;

	cmd = get_unaligned_le32(buf->data);
	pkt_len = get_unaligned_le32(buf->data + 4);

	return cmd && pkt_len >= 8 && pkt_len <= len;
}

enum mhi_sahara_tx_kind {
	MHI_SAHARA_TX_DATA,
	MHI_SAHARA_TX_HELLO_RESP,
	MHI_SAHARA_TX_DONE,
	MHI_SAHARA_TX_OTHER_CONTROL,
};

static enum mhi_sahara_tx_kind
mhi_sahara_tx_kind(const struct mhi_sahara_buf *buf, size_t len, u32 *cmd)
{
	u32 pkt_len;

	*cmd = 0;
	if (len < 8)
		return MHI_SAHARA_TX_DATA;

	*cmd = get_unaligned_le32(buf->data);
	pkt_len = get_unaligned_le32(buf->data + 4);

	if (*cmd == SAHARA_HELLO_RESP_CMD && len == SAHARA_HELLO_RESP_LEN &&
	    pkt_len == SAHARA_HELLO_RESP_LEN)
		return MHI_SAHARA_TX_HELLO_RESP;

	if (*cmd == SAHARA_DONE_CMD && len == SAHARA_DONE_LEN &&
	    pkt_len == SAHARA_DONE_LEN)
		return MHI_SAHARA_TX_DONE;

	if (*cmd && pkt_len >= 8 && pkt_len == len)
		return MHI_SAHARA_TX_OTHER_CONTROL;

	return MHI_SAHARA_TX_DATA;
}

static size_t
mhi_sahara_tx_raw_rx_len(const struct mhi_sahara_buf *buf, size_t len)
{
	u64 raw_len;
	u32 cmd, pkt_len;

	if (len < 8)
		return 0;

	cmd = get_unaligned_le32(buf->data);
	pkt_len = get_unaligned_le32(buf->data + 4);

	if (cmd == SAHARA_MEMORY_READ_CMD && len == 16 && pkt_len == 16)
		return get_unaligned_le32(buf->data + 12);

	if (cmd != SAHARA_MEMORY_READ64_CMD || len != 24 || pkt_len != 24)
		return 0;

	raw_len = get_unaligned_le64(buf->data + 16);
	if (raw_len > SIZE_MAX)
		return 0;

	return raw_len;
}

static unsigned int
mhi_sahara_hello_restart_delay(struct mhi_sahara_dev *sahara,
			       const struct mhi_sahara_buf *buf)
{
	u32 mode;

	sahara->hello_resp_count++;

	mode = get_unaligned_le32(buf->data + 20);
	if (mode == SAHARA_MODE_COMMAND &&
	    mhi_sahara_restart_after_command_hello_resp_ms)
		return mhi_sahara_restart_after_command_hello_resp_ms;

	if (sahara->hello_resp_count == 1 &&
	    mhi_sahara_restart_after_first_hello_resp_ms)
		return mhi_sahara_restart_after_first_hello_resp_ms;

	if (sahara->hello_resp_count > 1 &&
	    mhi_sahara_restart_after_next_hello_resp_ms)
		return mhi_sahara_restart_after_next_hello_resp_ms;

	if (mhi_sahara_restart_after_hello_resp_ms)
		return mhi_sahara_restart_after_hello_resp_ms;

	return mhi_sahara_restart_after_ul_ms;
}

static unsigned int
mhi_sahara_tx_restart_delay(struct mhi_sahara_dev *sahara,
			    const struct mhi_sahara_buf *buf, size_t len, u32 *cmd)
{
	bool typed_restart;

	if (!sahara->is_sahara)
		return 0;

	switch (mhi_sahara_tx_kind(buf, len, cmd)) {
	case MHI_SAHARA_TX_HELLO_RESP:
		return mhi_sahara_hello_restart_delay(sahara, buf);
	case MHI_SAHARA_TX_DONE:
		if (mhi_sahara_restart_after_done_ms)
			return mhi_sahara_restart_after_done_ms;
		return mhi_sahara_restart_after_ul_ms;
	case MHI_SAHARA_TX_DATA:
		if (mhi_sahara_restart_after_data_ms)
			return mhi_sahara_restart_after_data_ms;
		if (mhi_sahara_restart_control_only)
			return 0;
		return mhi_sahara_restart_after_ul_ms;
	case MHI_SAHARA_TX_OTHER_CONTROL:
		if (*cmd == SAHARA_SWITCH_MODE_CMD &&
		    mhi_sahara_restart_after_switch_ms)
			return mhi_sahara_restart_after_switch_ms;
		typed_restart = mhi_sahara_restart_after_hello_resp_ms ||
				mhi_sahara_restart_after_first_hello_resp_ms ||
				mhi_sahara_restart_after_next_hello_resp_ms ||
				mhi_sahara_restart_after_command_hello_resp_ms ||
				mhi_sahara_restart_after_switch_ms ||
				mhi_sahara_restart_after_done_ms ||
				mhi_sahara_restart_after_data_ms;
		if (typed_restart || mhi_sahara_restart_control_only)
			return 0;
		return mhi_sahara_restart_after_ul_ms;
	}

	return 0;
}

static void mhi_sahara_purge_ready(struct mhi_sahara_dev *sahara)
{
	struct mhi_sahara_buf *buf, *tmp;
	unsigned long flags;

	mutex_lock(&sahara->read_lock);
	spin_lock_irqsave(&sahara->rx_lock, flags);
	list_for_each_entry_safe(buf, tmp, &sahara->rx_ready, node) {
		list_del(&buf->node);
		kfree(buf);
	}
	sahara->rx_ready_count = 0;
	spin_unlock_irqrestore(&sahara->rx_lock, flags);
	mutex_unlock(&sahara->read_lock);
}

static bool mhi_sahara_has_ready(struct mhi_sahara_dev *sahara)
{
	unsigned long flags;
	bool ready;

	spin_lock_irqsave(&sahara->rx_lock, flags);
	ready = !list_empty(&sahara->rx_ready);
	spin_unlock_irqrestore(&sahara->rx_lock, flags);

	return ready;
}

static bool mhi_sahara_read_wake(struct mhi_sahara_dev *sahara)
{
	return mhi_sahara_has_ready(sahara) ||
	       !test_bit(MHI_SAHARA_OPEN, &sahara->flags) ||
	       test_bit(MHI_SAHARA_REMOVING, &sahara->flags);
}

static bool mhi_sahara_write_wake(struct mhi_sahara_dev *sahara)
{
	return !mhi_queue_is_full(sahara->mhi_dev, DMA_TO_DEVICE) ||
	       !test_bit(MHI_SAHARA_OPEN, &sahara->flags) ||
	       test_bit(MHI_SAHARA_REMOVING, &sahara->flags);
}

static void mhi_sahara_rx_budget_inc(struct mhi_sahara_dev *sahara)
{
	unsigned long flags;

	spin_lock_irqsave(&sahara->rx_lock, flags);
	sahara->rx_budget++;
	if (test_bit(MHI_SAHARA_RX_REFILL, &sahara->flags))
		schedule_work(&sahara->rx_refill);
	spin_unlock_irqrestore(&sahara->rx_lock, flags);
}

static bool mhi_sahara_rx_budget_dec(struct mhi_sahara_dev *sahara)
{
	unsigned long flags;
	bool ret = false;

	spin_lock_irqsave(&sahara->rx_lock, flags);
	if (sahara->rx_budget && test_bit(MHI_SAHARA_RX_REFILL, &sahara->flags)) {
		sahara->rx_budget--;
		ret = true;
	}
	spin_unlock_irqrestore(&sahara->rx_lock, flags);

	return ret;
}

static void mhi_sahara_event_poll_work(struct work_struct *work)
{
	struct mhi_sahara_dev *sahara;

	sahara = container_of(to_delayed_work(work), struct mhi_sahara_dev,
			      event_poll);

	if (!test_bit(MHI_SAHARA_RX_REFILL, &sahara->flags))
		return;

	mhi_sdx55m_drain_events(sahara->mhi_dev);
	schedule_delayed_work(&sahara->event_poll,
			      msecs_to_jiffies(MHI_SAHARA_EVENT_POLL_MS));
}

static void mhi_sahara_poll_tx_completions(struct mhi_sahara_dev *sahara,
					   unsigned int target_seq)
{
	struct mhi_device *mhi_dev = sahara->mhi_dev;
	unsigned long deadline;

	if (!mhi_sahara_post_write_poll_ms)
		return;

	deadline = jiffies + msecs_to_jiffies(mhi_sahara_post_write_poll_ms);
	do {
		mhi_sdx55m_drain_events(mhi_dev);
		if (mhi_sahara_tx_done(sahara, target_seq))
			return;
		if (!test_bit(MHI_SAHARA_OPEN, &sahara->flags) ||
		    test_bit(MHI_SAHARA_REMOVING, &sahara->flags))
			return;
		usleep_range(MHI_SAHARA_TX_POLL_SLEEP_US,
			     MHI_SAHARA_TX_POLL_SLEEP_US * 2);
	} while (time_before(jiffies, deadline));

	mhi_sdx55m_drain_events(mhi_dev);
	if (!mhi_sahara_tx_done(sahara, target_seq))
		dev_warn_ratelimited(&mhi_dev->dev,
				     "Timed out polling SDX55M SAHARA TX completions seq=%d target=%u\n",
				     atomic_read(&sahara->tx_seq), target_seq);
}

static void mhi_sahara_refill_work(struct work_struct *work)
{
	struct mhi_sahara_dev *sahara;
	struct mhi_device *mhi_dev;

	sahara = container_of(work, struct mhi_sahara_dev, rx_refill);
	mhi_dev = sahara->mhi_dev;

	while (mhi_sahara_rx_budget_dec(sahara)) {
		struct mhi_sahara_buf *buf;
		int ret;

		buf = kzalloc(struct_size(buf, data, MHI_SAHARA_RX_MTU),
			      GFP_KERNEL);
		if (!buf) {
			mhi_sahara_rx_budget_inc(sahara);
			break;
		}

		ret = mhi_queue_buf(mhi_dev, DMA_FROM_DEVICE, buf->data,
				    MHI_SAHARA_RX_MTU, MHI_EOT);
		if (ret) {
			dev_err(&mhi_dev->dev, "Failed to queue SAHARA RX buffer: %d\n",
				ret);
			kfree(buf);
			mhi_sahara_rx_budget_inc(sahara);
			break;
		}

		mhi_sdx55m_drain_events(mhi_dev);
	}
}

static int mhi_sahara_prepare_locked(struct mhi_sahara_dev *sahara)
{
	int ret;

	if (test_bit(MHI_SAHARA_PREPARED, &sahara->flags))
		return 0;

	ret = mhi_prepare_for_transfer(sahara->mhi_dev);
	if (ret)
		return ret;

	set_bit(MHI_SAHARA_PREPARED, &sahara->flags);
	return 0;
}

static void mhi_sahara_start_rx(struct mhi_sahara_dev *sahara)
{
	unsigned long flags;

	spin_lock_irqsave(&sahara->rx_lock, flags);
	sahara->rx_budget = mhi_get_free_desc_count(sahara->mhi_dev,
						    DMA_FROM_DEVICE);
	set_bit(MHI_SAHARA_RX_REFILL, &sahara->flags);
	spin_unlock_irqrestore(&sahara->rx_lock, flags);

	mhi_sahara_refill_work(&sahara->rx_refill);
	schedule_delayed_work(&sahara->event_poll,
			      msecs_to_jiffies(MHI_SAHARA_EVENT_POLL_MS));
}

static void mhi_sahara_stop_rx(struct mhi_sahara_dev *sahara)
{
	clear_bit(MHI_SAHARA_RX_REFILL, &sahara->flags);
	cancel_delayed_work_sync(&sahara->sahara_restart);
	cancel_delayed_work_sync(&sahara->event_poll);
	cancel_work_sync(&sahara->rx_refill);
}

static void mhi_sahara_restart_work(struct work_struct *work)
{
	struct mhi_sahara_dev *sahara;
	struct mhi_device *mhi_dev;
	int ret;

	sahara = container_of(to_delayed_work(work), struct mhi_sahara_dev,
			      sahara_restart);
	mhi_dev = sahara->mhi_dev;

	if (!sahara->is_sahara)
		return;

	if (!test_bit(MHI_SAHARA_OPEN, &sahara->flags) ||
	    !test_bit(MHI_SAHARA_RX_REFILL, &sahara->flags) ||
	    test_bit(MHI_SAHARA_REMOVING, &sahara->flags))
		return;

	mutex_lock(&sahara->state_lock);
	if (!test_bit(MHI_SAHARA_OPEN, &sahara->flags) ||
	    test_bit(MHI_SAHARA_REMOVING, &sahara->flags))
		goto out_unlock;

	clear_bit(MHI_SAHARA_RX_REFILL, &sahara->flags);
	cancel_delayed_work_sync(&sahara->event_poll);
	cancel_work_sync(&sahara->rx_refill);

	dev_info(&mhi_dev->dev,
		 "Restarting SDX55M SAHARA pipe channels after UL completion\n");
	mhi_unprepare_from_transfer(mhi_dev);
	clear_bit(MHI_SAHARA_PREPARED, &sahara->flags);

	ret = mhi_sahara_prepare_locked(sahara);
	if (ret) {
		dev_err(&mhi_dev->dev,
			"Failed to restart SDX55M SAHARA pipe channels: %d\n",
			ret);
		goto out_unlock;
	}

	if (mhi_sahara_restart_resync_db)
		mhi_sdx55m_resync_sahara_doorbells(mhi_dev);

	sahara->raw_rx_remaining = 0;
	mhi_sahara_start_rx(sahara);

		if (mhi_sahara_restart_periodic &&
		    mhi_sahara_restart_after_ul_ms) {
			dev_info(&mhi_dev->dev,
				 "Re-scheduling periodic SDX55M SAHARA pipe restart delay_ms=%u\n",
				 mhi_sahara_restart_after_ul_ms);
		mod_delayed_work(system_wq, &sahara->sahara_restart,
				 msecs_to_jiffies(mhi_sahara_restart_after_ul_ms));
	}

out_unlock:
	mutex_unlock(&sahara->state_lock);
}

static int mhi_sahara_open(struct inode *inode, struct file *file)
{
	struct miscdevice *miscdev = file->private_data;
	struct mhi_sahara_dev *sahara;
	bool stop_kernel;
	int ret;

	sahara = container_of(miscdev, struct mhi_sahara_dev, miscdev);

	mutex_lock(&sahara->state_lock);
	if (test_bit(MHI_SAHARA_REMOVING, &sahara->flags)) {
		ret = -ENODEV;
		goto out_unlock;
	}
	if (test_and_set_bit(MHI_SAHARA_OPEN, &sahara->flags)) {
		ret = -EBUSY;
		goto out_unlock;
	}
	set_bit(MHI_SAHARA_USER_OWNED, &sahara->flags);
	stop_kernel = test_bit(MHI_SAHARA_KERNEL, &sahara->flags);
	mutex_unlock(&sahara->state_lock);

	if (stop_kernel)
		mhi_sahara_kernel_stop(sahara);

	mhi_sahara_purge_ready(sahara);

	mutex_lock(&sahara->state_lock);
	if (test_bit(MHI_SAHARA_REMOVING, &sahara->flags)) {
		clear_bit(MHI_SAHARA_OPEN, &sahara->flags);
		ret = -ENODEV;
		goto out_unlock;
	}

	ret = mhi_sahara_prepare_locked(sahara);
	if (ret) {
		clear_bit(MHI_SAHARA_OPEN, &sahara->flags);
		goto out_unlock;
	}

	sahara->raw_rx_remaining = 0;
	sahara->hello_resp_count = 0;
	file->private_data = sahara;
	mhi_sahara_start_rx(sahara);
	ret = 0;

out_unlock:
	mutex_unlock(&sahara->state_lock);
	return ret;
}

static int mhi_sahara_release(struct inode *inode, struct file *file)
{
	struct mhi_sahara_dev *sahara = file->private_data;

	clear_bit(MHI_SAHARA_OPEN, &sahara->flags);
	mhi_sahara_stop_rx(sahara);
	wake_up_interruptible(&sahara->read_wq);
	wake_up_interruptible(&sahara->write_wq);

	mutex_lock(&sahara->state_lock);
	mhi_sahara_purge_ready(sahara);
	if (mhi_sahara_unprepare_on_close &&
	    test_bit(MHI_SAHARA_PREPARED, &sahara->flags)) {
		mhi_unprepare_from_transfer(sahara->mhi_dev);
		clear_bit(MHI_SAHARA_PREPARED, &sahara->flags);
	}
	mutex_unlock(&sahara->state_lock);

	return 0;
}

static ssize_t mhi_sahara_read(struct file *file, char __user *buf,
			       size_t count, loff_t *ppos)
{
	struct mhi_sahara_dev *sahara = file->private_data;
	struct mhi_sahara_buf *rxbuf;
	unsigned long flags;
	size_t copied, avail;
	int ret;

	if (!count)
		return 0;

	for (;;) {
		if (mutex_lock_interruptible(&sahara->read_lock))
			return -ERESTARTSYS;

		spin_lock_irqsave(&sahara->rx_lock, flags);
		if (!list_empty(&sahara->rx_ready)) {
			rxbuf = list_first_entry(&sahara->rx_ready,
						 struct mhi_sahara_buf, node);
			spin_unlock_irqrestore(&sahara->rx_lock, flags);
			break;
		}
		spin_unlock_irqrestore(&sahara->rx_lock, flags);
		mutex_unlock(&sahara->read_lock);

		if (!test_bit(MHI_SAHARA_OPEN, &sahara->flags) ||
		    test_bit(MHI_SAHARA_REMOVING, &sahara->flags)) {
			return -EIO;
		}

		if (file->f_flags & O_NONBLOCK)
			return -EAGAIN;

		ret = wait_event_interruptible(sahara->read_wq,
					       mhi_sahara_read_wake(sahara));
		if (ret)
			return ret;
	}

	avail = rxbuf->len - rxbuf->pos;
	copied = min(count, avail);
	if (copy_to_user(buf, rxbuf->data + rxbuf->pos, copied)) {
		ret = -EFAULT;
		goto out_unlock;
	}

	rxbuf->pos += copied;
	if (rxbuf->pos == rxbuf->len) {
		spin_lock_irqsave(&sahara->rx_lock, flags);
		list_del(&rxbuf->node);
		sahara->rx_ready_count--;
		spin_unlock_irqrestore(&sahara->rx_lock, flags);
		kfree(rxbuf);
	}

	ret = copied;

out_unlock:
	mutex_unlock(&sahara->read_lock);
	return ret;
}

static ssize_t mhi_sahara_write(struct file *file, const char __user *buf,
				size_t count, loff_t *ppos)
{
	struct mhi_sahara_dev *sahara = file->private_data;
	unsigned int restart_delay_ms = 0;
	u32 restart_cmd = 0;
	unsigned int tx_start_seq;
	unsigned int tx_queued = 0;
	size_t queued = 0;
	int ret;

	if (!count)
		return 0;
	if (count > MHI_SAHARA_TX_MTU)
		return -EMSGSIZE;
	if (!test_bit(MHI_SAHARA_OPEN, &sahara->flags) ||
	    test_bit(MHI_SAHARA_REMOVING, &sahara->flags))
		return -EIO;

	if (mutex_lock_interruptible(&sahara->tx_lock))
		return -ERESTARTSYS;

	tx_start_seq = atomic_read(&sahara->tx_seq);

	while (queued < count) {
		struct mhi_sahara_buf *txbuf;
		enum mhi_flags flags;
		size_t raw_rx_len = 0;
		size_t chunk;
		bool last;

		while (mhi_queue_is_full(sahara->mhi_dev, DMA_TO_DEVICE)) {
			if (file->f_flags & O_NONBLOCK) {
				ret = queued ? queued : -EAGAIN;
				goto out_unlock;
			}

			ret = wait_event_interruptible(sahara->write_wq,
						       mhi_sahara_write_wake(sahara));
			if (ret) {
				if (queued)
					ret = queued;
				goto out_unlock;
			}
			if (!test_bit(MHI_SAHARA_OPEN, &sahara->flags) ||
			    test_bit(MHI_SAHARA_REMOVING, &sahara->flags)) {
				ret = queued ? queued : -EIO;
				goto out_unlock;
			}
		}

		chunk = min_t(size_t, count - queued, MHI_SAHARA_TX_CHUNK);
		last = queued + chunk == count;

		txbuf = kzalloc(struct_size(txbuf, data, chunk), GFP_KERNEL);
		if (!txbuf) {
			ret = queued ? queued : -ENOMEM;
			goto out_unlock;
		}
		txbuf->len = chunk;
		txbuf->rx_seq = atomic_read(&sahara->rx_seq);

		if (copy_from_user(txbuf->data, buf + queued, chunk)) {
			kfree(txbuf);
			ret = queued ? queued : -EFAULT;
			goto out_unlock;
		}

		if (!queued) {
			raw_rx_len = mhi_sahara_tx_raw_rx_len(txbuf, chunk);
			if (raw_rx_len) {
				sahara->raw_rx_remaining = raw_rx_len;
				dev_dbg(&sahara->mhi_dev->dev,
					"Expecting SAHARA raw memory DL bytes=%zu\n",
					raw_rx_len);
			}
			restart_delay_ms =
				mhi_sahara_tx_restart_delay(sahara, txbuf,
							    chunk,
							    &restart_cmd);
		}
		if (last) {
			txbuf->cmd = restart_cmd;
			txbuf->restart_delay_ms = restart_delay_ms;
			txbuf->restart_after_completion = restart_delay_ms != 0;
		}

		flags = last ? MHI_EOT : MHI_CHAIN;
		ret = mhi_queue_buf(sahara->mhi_dev, DMA_TO_DEVICE,
				    txbuf->data, txbuf->len, flags);
		if (ret) {
			if (raw_rx_len)
				sahara->raw_rx_remaining = 0;
			kfree(txbuf);
			ret = queued ? queued : ret;
			goto out_unlock;
		}

		queued += chunk;
		tx_queued++;
		mhi_sdx55m_drain_events(sahara->mhi_dev);
	}

	mhi_sahara_poll_tx_completions(sahara, tx_start_seq + tx_queued);
	ret = count;

out_unlock:
	mutex_unlock(&sahara->tx_lock);
	return ret;
}

static __poll_t mhi_sahara_poll(struct file *file, poll_table *wait)
{
	struct mhi_sahara_dev *sahara = file->private_data;
	__poll_t mask = 0;

	poll_wait(file, &sahara->read_wq, wait);
	poll_wait(file, &sahara->write_wq, wait);

	if (mhi_sahara_has_ready(sahara))
		mask |= EPOLLIN | EPOLLRDNORM;
	if (test_bit(MHI_SAHARA_OPEN, &sahara->flags) &&
	    !test_bit(MHI_SAHARA_REMOVING, &sahara->flags) &&
	    !mhi_queue_is_full(sahara->mhi_dev, DMA_TO_DEVICE))
		mask |= EPOLLOUT | EPOLLWRNORM;
	if (!test_bit(MHI_SAHARA_OPEN, &sahara->flags) ||
	    test_bit(MHI_SAHARA_REMOVING, &sahara->flags))
		mask |= EPOLLHUP;

	return mask;
}

static const struct file_operations mhi_sahara_fops = {
	.owner = THIS_MODULE,
	.open = mhi_sahara_open,
	.release = mhi_sahara_release,
	.read = mhi_sahara_read,
	.write = mhi_sahara_write,
	.poll = mhi_sahara_poll,
	.llseek = noop_llseek,
};

static int mhi_sahara_dump_set(const char *val, const struct kernel_param *kp)
{
	struct mhi_sahara_dev *sahara;
	bool trigger;
	int ret;

	ret = kstrtobool(val, &trigger);
	if (ret)
		return ret;
	if (!trigger)
		return 0;

	mutex_lock(&mhi_sahara_dump_lock);
	sahara = mhi_sahara_dump_dev;
	if (sahara)
		mhi_sdx55m_dump_sahara_state(sahara->mhi_dev);
	mutex_unlock(&mhi_sahara_dump_lock);

	return sahara ? 0 : -ENODEV;
}

static const struct kernel_param_ops mhi_sahara_dump_ops = {
	.set = mhi_sahara_dump_set,
};
module_param_cb(dump, &mhi_sahara_dump_ops, NULL, 0200);
MODULE_PARM_DESC(dump,
		 "Write 1 to dump SDX55M SBL SAHARA channel/event-ring state to dmesg");

/* -------------------------------------------------------------------------
 * Kernel-side SAHARA firmware downloader and EFS memory-debug support.
 *
 * The userspace pipe implementation above stays authoritative for the
 * /dev/mhi_pipe_2 contract.  This block mirrors the SDX50M module's kernel
 * state machine using the same MHI transport helpers and payloads, and is
 * only active while no userspace consumer owns the pipe.
 * ------------------------------------------------------------------------- */

static struct mhi_sahara_dev *sahara_pipe(struct sahara_context *context)
{
	return container_of(context, struct mhi_sahara_dev, ctx);
}

static void sahara_put_firmware(struct sahara_context *context)
{
	if (context->active_image_id == 0xffffffff)
		return;

	if (context->firmware) {
		if (context->raw_source) {
			vfree((void *)context->firmware->data);
			kfree((void *)context->firmware);
		} else {
			release_firmware(context->firmware);
		}
	}
	context->firmware = NULL;
	context->raw_source = false;
	context->active_image_id = 0xffffffff;
}

static void sahara_kernel_requeue_rx(struct sahara_context *context)
{
	struct mhi_sahara_dev *sahara = sahara_pipe(context);
	int ret;

	if (!test_bit(MHI_SAHARA_KERNEL, &sahara->flags) ||
	    test_bit(MHI_SAHARA_REMOVING, &sahara->flags))
		return;

	ret = mhi_queue_buf(context->mhi_dev, DMA_FROM_DEVICE, context->rx,
			    context->rx_size, MHI_EOT);
	if (ret)
		dev_err(&context->mhi_dev->dev, "Unable to requeue rx buf %d\n",
			ret);
}

static void sahara_send_reset(struct sahara_context *context)
{
	struct sahara_packet *pkt = context->tx[0];
	int ret;

	pkt->cmd = cpu_to_le32(SAHARA_RESET_CMD);
	pkt->length = cpu_to_le32(8);
	ret = mhi_queue_buf(context->mhi_dev, DMA_TO_DEVICE, pkt, 8, MHI_EOT);
	if (ret)
		dev_err(&context->mhi_dev->dev, "Unable to send reset %d\n",
			ret);
}

static void sahara_dump_acc(struct sahara_context *context, const void *src,
			    u32 len)
{
	u32 cur = context->dump_cur_entry;

	if (!context->dump_buf)
		return;
	if (cur >= context->dump_num_entries)
		return;
	if (len > context->dump_buf_size - context->dump_buf_offset) {
		dev_warn(&context->mhi_dev->dev,
			 "[crux] A127: dump overflow at %u (+%u > %u)\n",
			 context->dump_buf_offset, len, context->dump_buf_size);
		return;
	}
	memcpy(context->dump_buf + context->dump_buf_offset, src, len);
	context->dump_buf_offset += len;
	context->dump_sess[cur] += len;
}

static int sahara_dump_map_writeback(struct sahara_context *context,
				     char *buf, size_t buflen)
{
	const char *name;
	u32 image;
	struct file *dir;

	if (ramdump_enable || context->dump_num_entries != 1)
		return 0;

	name = (const char *)context->dump_entries[0].filename;
	if (!strncmp(name, "m9kefs1", 7))
		image = 0x10;
	else if (!strncmp(name, "m9kefs2", 7))
		image = 0x11;
	else if (!strncmp(name, "m9kefs3", 7))
		image = 0x14;
	else
		return 0;

	dir = filp_open("/var/lib/mhi-modem/efs/writeback", O_DIRECTORY, 0);
	if (IS_ERR(dir))
		return 0;
	filp_close(dir, NULL);

	snprintf(buf, buflen, "%swriteback/image%u.bin",
		 "/var/lib/mhi-modem/efs/", image);
	dev_info(&context->mhi_dev->dev,
		 "[crux] EFS NV %s -> writeback/image%u.bin\n", name, image);
	return 1;
}

static void sahara_dump_prime_path(struct sahara_context *context)
{
	u32 idx = context->dump_file_counter & 7;

	if (ramdump_enable) {
		snprintf(context->dump_path, sizeof(context->dump_path),
			 "%sramdump_%u.bin", ramdump_dir, idx);
		return;
	}

	if (sahara_dump_map_writeback(context, context->dump_path,
				      sizeof(context->dump_path)))
		return;

	snprintf(context->dump_path, sizeof(context->dump_path),
		 "%sefs_dump_%u.bin", "/var/lib/mhi-modem/efs/", idx);
}

static void sahara_dump_save_progress(struct sahara_context *context)
{
	char *buf;
	struct file *f;
	struct timespec64 tv;
	loff_t pos = 0;
	int off = 0;
	u32 i;

	if (!ramdump_enable || !context->dump_num_entries)
		return;

	buf = kmalloc(0x1000, GFP_KERNEL);
	if (!buf)
		return;

	ktime_get_coarse_real_ts64(&tv);
	off += scnprintf(buf + off, 0x1000 - off, "CRUXRDMP2\n");
	off += scnprintf(buf + off, 0x1000 - off, "ts=%lld\n", (long long)tv.tv_sec);
	off += scnprintf(buf + off, 0x1000 - off, "idx=%u\n",
			 context->dump_file_counter);
	off += scnprintf(buf + off, 0x1000 - off,
			 "tab_addr=0x%x tab_len=0x%x\n",
			 context->dump_tab_addr, context->dump_tab_len);
	off += scnprintf(buf + off, 0x1000 - off, "n=%u\n",
			 context->dump_num_entries);

	for (i = 0; i < context->dump_num_entries &&
	     i < SAHARA_MAX_DUMP_ENTRIES && off < 0xed8; i++)
		off += scnprintf(buf + off, 0x1000 - off, "e%u=%x %x %x\n", i,
				 le32_to_cpu(context->dump_entries[i].addr),
				 le32_to_cpu(context->dump_entries[i].length),
				 context->dump_done[i] + context->dump_sess[i]);

	f = filp_open(ramdump_state_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (!IS_ERR(f)) {
		kernel_write(f, buf, off, &pos);
		filp_close(f, NULL);
	}
	kfree(buf);
}

static bool sahara_dump_load_progress(struct sahara_context *context)
{
	char *buf, *p;
	struct file *f;
	struct timespec64 tv;
	loff_t pos = 0;
	long long n = 0, idx = 0, ts = 0, now;
	unsigned int ta = 0, tl = 0;
	int ret = -EINVAL;
	bool ok = false;

	if (!ramdump_resume || !ramdump_enable ||
	    !context->dump_num_entries)
		return false;

	buf = kmalloc(0x1000, GFP_KERNEL);
	if (!buf)
		return false;

	f = filp_open(ramdump_state_path, O_RDONLY, 0);
	if (IS_ERR(f))
		goto out_free;

	ret = kernel_read(f, buf, 0xfff, &pos);
	filp_close(f, NULL);
	if (ret <= 0)
		goto out_free;
	buf[ret] = '\0';

	p = buf;
	while (*p) {
		char *nl = strchr(p, '\n');

		if (nl)
			*nl = '\0';

		if (!strncmp(p, "ts=", 3)) {
			if (kstrtoll(p + 3, 10, &ts))
				goto out_clear;
		} else if (!strncmp(p, "idx=", 4)) {
			if (kstrtoll(p + 4, 10, &idx))
				goto out_clear;
		} else if (p[0] == 'n' && p[1] == '=') {
			if (kstrtoll(p + 2, 10, &n))
				goto out_clear;
		} else if (!strncmp(p, "tab_addr=", 9)) {
			if (sscanf(p + 9, "0x%x tab_len=0x%x", &ta, &tl) != 2)
				goto out_clear;
		} else if (p[0] == 'e' && p[1] >= '0' && p[1] <= '9') {
			unsigned int ei, ea, el, ed;
			u32 entry_len;

			if (sscanf(p + 1, "%u=%x %x %x", &ei, &ea, &el, &ed) != 4)
				goto out_clear;
			if (ei >= SAHARA_MAX_DUMP_ENTRIES || ei >= context->dump_num_entries)
				goto out_clear;
			entry_len = le32_to_cpu(context->dump_entries[ei].length);
			if (le32_to_cpu(context->dump_entries[ei].addr) != ea ||
			    entry_len != el || entry_len < ed)
				goto out_clear;
			context->dump_done[ei] = ed;
		}

		if (!nl)
			break;
		p = nl + 1;
	}

	ktime_get_coarse_real_ts64(&tv);
	now = tv.tv_sec;
	if (context->dump_num_entries == (u32)n &&
	    context->dump_tab_addr == ta && context->dump_tab_len == tl &&
	    ts > 0 && ts <= now && (now - ts) <= (long long)ramdump_resume_window_s) {
		context->dump_file_counter = idx & 7;
		context->dump_file_created = true;
		dev_info(&context->mhi_dev->dev,
			 "[crux] resuming dump session idx=%lld\n", idx);
		ok = true;
	} else {
out_clear:
		memset(context->dump_done, 0, sizeof(context->dump_done));
		memset(context->dump_sess, 0, sizeof(context->dump_sess));
		memset(context->dump_written, 0, sizeof(context->dump_written));
		context->dump_file_created = false;
	}
out_free:
	kfree(buf);
	return ok;
}

static int sahara_dump_write_file(struct sahara_context *context)
{
	struct file *f;
	char alt[80];
	u32 i;
	int ret = 0;

	if (!context->dump_buf)
		return -EINVAL;

	f = filp_open(context->dump_path,
		      context->dump_file_created ?
		      (O_WRONLY | O_CREAT) :
		      (O_WRONLY | O_CREAT | O_TRUNC), 0644);
	if (IS_ERR(f) && PTR_ERR(f) == -ENOENT && ramdump_enable) {
		memset(alt, 0, sizeof(alt));
		snprintf(alt, sizeof(alt), "%sramdump_%u.bin",
			 "/var/lib/mhi-modem/efs/",
			 context->dump_file_counter & 7);
		f = filp_open(alt, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (IS_ERR(f))
			return PTR_ERR(f);
		sized_strscpy(context->dump_path, alt, sizeof(context->dump_path));
		dev_info(&context->mhi_dev->dev,
			 "ramdump dir missing, falling back to %s\n", alt);
	} else if (IS_ERR(f)) {
		return PTR_ERR(f);
	}

	if (context->dump_num_entries) {
		u32 file_base = 0;
		u32 buf_base = 0;

		for (i = 0; i < context->dump_num_entries &&
		     i < SAHARA_MAX_DUMP_ENTRIES; i++) {
			u32 sess = context->dump_sess[i];

			file_base += context->dump_done[i];
			if (context->dump_written[i] < sess) {
				loff_t pos = (loff_t)(file_base +
						     context->dump_written[i]);
				size_t len = sess - context->dump_written[i];
				ssize_t written;

				written = kernel_write(f,
					context->dump_buf + buf_base +
						context->dump_written[i],
					len, &pos);
				if (written != len) {
					filp_close(f, NULL);
					context->dump_file_created = true;
					return -EIO;
				}
				context->dump_written[i] = sess;
			}
			file_base += sess;
			buf_base += sess;
		}
	}

	filp_close(f, NULL);
	context->dump_file_created = true;
	sahara_dump_save_progress(context);
	return ret;
}

static bool sahara_file_exists(const char *path)
{
	struct file *f = filp_open(path, O_RDONLY, 0);

	if (IS_ERR(f))
		return false;
	filp_close(f, NULL);
	return true;
}

static int sahara_load_raw(struct sahara_context *context, const char *path)
{
	char simpath[256];
	const char *open_path = path;
	struct file *f;
	struct inode *inode;
	loff_t size;
	void *data;
	struct firmware *fw;
	loff_t pos = 0;
	ssize_t n;

	if (sim_root && *sim_root && path) {
		const char *base = strrchr(path, '/');

		if (strstr(path, "by-partlabel/") && base &&
		    snprintf(simpath, sizeof(simpath), "%s/%s", sim_root,
			     base + 1) < sizeof(simpath)) {
			f = filp_open(simpath, O_RDONLY, 0);
			if (!IS_ERR(f)) {
				filp_close(f, NULL);
				open_path = simpath;
				dev_info(&context->mhi_dev->dev,
					 "[crux] sim partition in use: %s -> %s\n",
					 path, simpath);
			}
		}
	}

	f = filp_open(open_path, O_RDONLY, 0);
	if (IS_ERR(f))
		return PTR_ERR(f);

	inode = file_inode(f);
	size = i_size_read(inode);
	if (S_ISBLK(inode->i_mode)) {
		struct block_device *bdev = file_bdev(f);

		if (bdev)
			size = bdev_nr_bytes(bdev);
	}

	if (size <= 0 || size > SAHARA_MAX_IMAGE_SIZE) {
		dev_err(&context->mhi_dev->dev,
			"raw source %s bad size %lld\n", open_path, size);
		filp_close(f, NULL);
		return -EINVAL;
	}

	data = vmalloc(size);
	if (!data) {
		filp_close(f, NULL);
		return -ENOMEM;
	}

	n = kernel_read(f, data, size, &pos);
	filp_close(f, NULL);
	if (n != size) {
		dev_err(&context->mhi_dev->dev,
			"raw source %s short read %zd/%lld\n", open_path, n, size);
		vfree(data);
		return -EIO;
	}

	fw = kmalloc(sizeof(*fw), GFP_KERNEL);
	if (!fw) {
		vfree(data);
		return -ENOMEM;
	}
	fw->size = size;
	fw->data = data;
	fw->priv = NULL;
	context->firmware = fw;
	context->raw_source = true;
	return 0;
}

static const char *sahara_image_fw_name(u32 image_id)
{
	switch (image_id) {
	case 9:
	case 34:
		return "qcom/sdx50m/mdmddr.mbn";
	case 16:
		return "qcom/sdx50m/efs1.bin";
	case 17:
		return "qcom/sdx50m/efs2.bin";
	case 20:
		return "qcom/sdx50m/efs3.bin";
	default:
		return NULL;
	}
}

static int sahara_find_image(struct sahara_context *context, u32 image_id)
{
	const char *name, *fw_name, *efs_name;
	char fwname[64], path[256], simpath[256];
	const struct firmware *probe_fw = NULL;
	struct file *f;
	loff_t size;
	char *dirs, *p, *dir;
	bool sim_used = false;
	int ret;

	if (context->active_image_id == image_id)
		return 0;

	if (context->active_image_id != 0xffffffff) {
		dev_err(&context->mhi_dev->dev,
			"image id %d is not valid as %d is active\n",
			image_id, context->active_image_id);
		return -EBUSY;
	}

	if (image_id >= context->table_size ||
	    !context->image_table[image_id]) {
		dev_err(&context->mhi_dev->dev,
			"request for unknown image: %d\n", image_id);
		return -EINVAL;
	}

	if (!sahara_ufs_gate_done)
		sahara_ufs_gate_done = true;

	if (image_id == 0x10 || image_id == 0x11 || image_id == 0x14) {
		if (image_id == 0x11)
			efs_name = "efs2.bin";
		else if (image_id == 0x14)
			efs_name = "efs3.bin";
		else
			efs_name = "efs1.bin";

		memset(fwname, 0, sizeof(fwname));
		snprintf(fwname, sizeof(fwname), "qcom/sdx50m/%s", efs_name);
		ret = firmware_request_nowarn(&probe_fw, fwname,
					      &context->mhi_dev->dev);
		if (!ret) {
			if (probe_fw->size <= 0x201)
				dev_info(&context->mhi_dev->dev,
					 "[crux A156] EFS image %d: %s is still blank template (%zu B), no dump yet\n",
					 image_id, fwname, probe_fw->size);
			else
				dev_info(&context->mhi_dev->dev,
					 "[crux A156] EFS image %d: responder dump present (%s, %zu B)\n",
					 image_id, fwname, probe_fw->size);
			release_firmware(probe_fw);
		} else {
			dev_info(&context->mhi_dev->dev,
				 "[crux A156] EFS image %d: firmware probe %s failed %d, using current table\n",
				 image_id, fwname, ret);
		}

		if (efs_dump_dirs && *efs_dump_dirs) {
			dirs = kstrdup(efs_dump_dirs, GFP_KERNEL);
			if (dirs) {
				p = dirs;
				while ((dir = strsep(&p, ":"))) {
					if (!*dir)
						continue;
					snprintf(path, sizeof(path), "%s/%s", dir,
						 efs_name);
					f = filp_open(path, O_RDONLY, 0);
					if (IS_ERR(f))
						continue;
					size = i_size_read(file_inode(f));
					filp_close(f, NULL);
					if (size <= 0 || size > SAHARA_MAX_IMAGE_SIZE)
						continue;
					kfree(dirs);
					ret = sahara_load_raw(context, path);
					if (!ret) {
						context->active_image_id = image_id;
						dev_info(&context->mhi_dev->dev,
							 "[crux A144] loaded EFS image %d from responder dump %s (%zu bytes)\n",
							 image_id, path,
							 (size_t)size);
						return 0;
					}
					dev_warn(&context->mhi_dev->dev,
						 "[crux A144] dump %s load failed %d, falling back\n",
						 path, ret);
					goto fallback;
				}
				kfree(dirs);
			}
		}
	}

fallback:
	memset(fwname, 0, sizeof(fwname));
	name = context->image_table[image_id];
	snprintf(fwname, sizeof(fwname), "%s", name);

	if (sim_root && *sim_root) {
		const char *base = strrchr(name, '/');

		base = base ? base + 1 : name;
		if (snprintf(simpath, sizeof(simpath), "%s/%s", sim_root,
			     base) < sizeof(simpath)) {
			f = filp_open(simpath, O_RDONLY, 0);
			if (!IS_ERR(f)) {
				filp_close(f, NULL);
				name = simpath;
				sim_used = true;
				dev_info(&context->mhi_dev->dev,
					 "[crux] sim image in use: %s -> %s\n",
					 context->image_table[image_id], simpath);
			}
		}
	}

	fw_name = sahara_image_fw_name(image_id);
	if (!sim_used && fw_name) {
		ret = firmware_request_nowarn(&context->firmware, fw_name,
					      &context->mhi_dev->dev);
		if (!ret) {
			dev_info(&context->mhi_dev->dev,
				 "[crux A152] image %d via firmware API: %s (%zu bytes)\n",
				 image_id, fw_name, context->firmware->size);
			context->active_image_id = image_id;
			context->raw_source = false;
			return 0;
		}
		dev_warn(&context->mhi_dev->dev,
			 "[crux A152] firmware API %s failed %d, trying raw partition\n",
			 fw_name, ret);
	}

	if (name[0] == '/') {
		ret = sahara_load_raw(context, name);
	} else {
		ret = firmware_request_nowarn(&context->firmware, name,
					      &context->mhi_dev->dev);
		if (!ret) {
			dev_info(&context->mhi_dev->dev,
				 "loaded firmware image %d: %s (%zu bytes)\n",
				 image_id, name, context->firmware->size);
			context->active_image_id = image_id;
			context->raw_source = false;
			return 0;
		}
		dev_warn(&context->mhi_dev->dev,
			 "firmware API %s failed %d, trying raw partition\n",
			 name, ret);
	}

	if (ret) {
		if (sahara_find_err_logged < 5) {
			sahara_find_err_logged++;
			dev_err(&context->mhi_dev->dev,
				"request for image id %d / file %s failed %d\n",
				image_id, context->image_table[image_id], ret);
		}
		return ret;
	}

	context->active_image_id = image_id;
	dev_info(&context->mhi_dev->dev,
		 "loaded firmware image %d: %s (%zu bytes)\n",
		 image_id, name, context->firmware->size);
	return 0;
}

static int sahara_send_batch(struct sahara_context *context)
{
	u32 i = 0;

	while (context->xfer_remaining) {
		u32 len = min_t(u32, context->xfer_remaining, 0xffff);
		enum mhi_flags flags = MHI_CHAIN;
		int ret;

		memcpy(context->tx[i],
		       context->firmware->data + context->xfer_offset, len);
		context->xfer_offset += len;
		context->xfer_remaining -= len;
		context->xfer_bufs_pending++;

		if (!context->xfer_remaining || i == 8)
			flags = MHI_EOT;

		ret = mhi_queue_buf(context->mhi_dev, DMA_TO_DEVICE,
				    context->tx[i], len, flags);
		if (ret) {
			dev_err(&context->mhi_dev->dev,
				"Unable to send data response %d\n", ret);
			return ret;
		}

		i++;
		if (i == 9)
			break;
	}
	return 0;
}

static int sahara_send_memory_read(struct sahara_context *context, u32 addr,
				   u32 size)
{
	struct sahara_packet *pkt = context->tx[0];
	int ret;

	pkt->cmd = cpu_to_le32(SAHARA_MEMORY_READ_CMD);
	pkt->length = cpu_to_le32(16);
	pkt->memory_read.addr = cpu_to_le32(addr);
	pkt->memory_read.size = cpu_to_le32(size);
	ret = mhi_queue_buf(context->mhi_dev, DMA_TO_DEVICE, pkt, 16, MHI_EOT);
	if (ret)
		dev_err(&context->mhi_dev->dev,
			"Failed to send MEMORY_READ addr=0x%x size=0x%x: %d\n",
			addr, size, ret);
	return ret;
}

static void sahara_dump_recover_work(struct work_struct *work)
{
	struct delayed_work *dwork = to_delayed_work(work);
	struct sahara_context *context = container_of(dwork,
		struct sahara_context, dump_recover_work);
	bool powered = false, mission = false, mdm_ready = false;

	if (!ramdump_reconnect || !context->dump_interrupted)
		return;

	if (!crux_esoc_get_state(&powered, &mission, &mdm_ready) ||
	    !powered || !mdm_ready) {
		struct pci_dev *pdev;

		dev_warn(&context->mhi_dev->dev,
			 "[crux] dump reconnect: link down, retraining\n");
		pdev = pci_get_device(0x17cb, 0x305, NULL);
		if (pdev) {
			int i;

			dev_warn(&pdev->dev,
				 "[crux] dump reconnect: retrain link\n");
			for (i = 0; i < 2; i++) {
				pcie_capability_clear_and_set_word_locked(pdev,
					PCI_EXP_LNKCTL, 0, PCI_EXP_LNKCTL_RL);
				msleep(200);
			}
			pci_dev_put(pdev);
		}
	} else {
		dev_info(&context->mhi_dev->dev,
			 "[crux] dump reconnect: link is back\n");
		context->dump_interrupted = false;
	}
}

static void sahara_retry_worker(struct work_struct *work)
{
	struct delayed_work *dwork = to_delayed_work(work);
	struct sahara_context *context = container_of(dwork,
		struct sahara_context, retry_work);
	int ret;

	ret = sahara_find_image(context, context->pending_image);
	if (ret) {
		context->retry_count++;
		if (context->retry_count < 30) {
			dev_info(&context->mhi_dev->dev,
				 "Firmware not available yet (attempt %u/%u), retrying in %dms\n",
				 context->retry_count, 30, 1000);
			queue_delayed_work(system_wq, &context->retry_work,
					   msecs_to_jiffies(1000));
			return;
		}
		dev_err(&context->mhi_dev->dev,
			"Firmware retry exhausted after %u attempts for image %u\n",
			context->retry_count, context->pending_image);
		sahara_send_reset(context);
		return;
	}

	dev_info(&context->mhi_dev->dev,
		 "Firmware loaded on retry %u for image %u\n",
		 context->retry_count, context->pending_image);
	context->retry_count = 0;

	if (context->pending_offset < context->firmware->size &&
	    (u64)context->pending_offset + context->pending_len <=
	    context->firmware->size) {
		context->xfer_offset = context->pending_offset;
		context->xfer_remaining = context->pending_len;
		context->xfer_bufs_pending = 0;
		sahara_send_batch(context);
		return;
	}

	dev_err(&context->mhi_dev->dev,
		"read_data out of bounds after retry: offset=%u len=%u size=%zu\n",
		context->pending_offset, context->pending_len,
		context->firmware->size);
	sahara_send_reset(context);
}

static void sahara_poll_events(struct work_struct *work)
{
	struct delayed_work *dwork = to_delayed_work(work);
	struct sahara_context *context = container_of(dwork,
		struct sahara_context, poll_work);
	struct mhi_sahara_dev *sahara = sahara_pipe(context);
	struct mhi_device *mhi_dev = context->mhi_dev;
	enum mhi_ee_type ee;

	if (!test_bit(MHI_SAHARA_KERNEL, &sahara->flags) ||
	    test_bit(MHI_SAHARA_REMOVING, &sahara->flags))
		return;

	mhi_sdx55m_drain_events(mhi_dev);

	ee = mhi_get_exec_env(mhi_dev->mhi_cntrl);
	if (context->last_ee != ee) {
		dev_info(&mhi_dev->dev, "EE changed: %d -> %d\n",
			 context->last_ee, ee);
		context->last_ee = ee;
	}

	if (ee == MHI_EE_AMSS) {
		context->amss_wait_count++;
		if (context->amss_wait_count == 15)
			dev_warn(&mhi_dev->dev,
				 "[crux] AMSS likely (EE=%d, fw_done=%d), mission mode transition requested\n",
				 ee, context->fw_session_done);
	} else if (ee == MHI_EE_SBL) {
		context->amss_wait_count = 0;
		if (context->fw_session_done &&
		    context->last_rx_jiffies &&
		    time_after(jiffies,
			       context->last_rx_jiffies + msecs_to_jiffies(1250)))
			context->amss_wait_count = 1;
	} else {
		context->amss_wait_count = 0;
	}

	if (ee == MHI_EE_SBL && sahara_nudge_enable &&
	    !context->fw_session_done && !context->is_dump_mode &&
	    !atomic_read(&crux_sahara_hello_cnt)) {
		if (context->poll_count > 0 &&
		    !(context->poll_count % 3) &&
		    context->nudge_count < 20) {
			context->nudge_count++;
			dev_info(&mhi_dev->dev,
				 "[crux A142b] no HELLO in SBL (poll %d), kick doorbells (#%d)\n",
				 context->poll_count, context->nudge_count);
			mhi_sdx55m_kick_sahara_doorbells(mhi_dev);
		}
	}

	if (context->nudge_count >= 20 && !context->rescue_started &&
	    !context->fw_session_done &&
	    !atomic_read(&crux_sahara_hello_cnt)) {
		context->rescue_started = true;
		sahara_rescue_mode = true;
		queue_work(system_wq, &context->rescue_work);
	}

	context->poll_count++;
	if (context->poll_count < 1000)
		queue_delayed_work(system_wq, &context->poll_work,
				   msecs_to_jiffies(50));
}

static void sahara_dump_flush_work(struct work_struct *work)
{
	struct delayed_work *dwork = to_delayed_work(work);
	struct sahara_context *context = container_of(dwork,
		struct sahara_context, dump_flush_work);
	int ret;

	if (!context->dump_flush_pending || !context->dump_buf ||
	    !context->dump_buf_offset)
		return;

	ret = sahara_dump_write_file(context);
	if (!ret) {
		dev_info(&context->mhi_dev->dev,
			 "EFS dump saved: %s (%u bytes, tries=%u)\n",
			 context->dump_path, context->dump_buf_offset,
			 context->dump_flush_tries);
		if (!context->dump_flush_keep)
			goto drop;
		context->dump_flush_pending = false;
		context->dump_flush_tries = 0;
		dev_info(&context->mhi_dev->dev,
			 "[crux] A119: partial dump flushed %u bytes to %s\n",
			 context->dump_buf_offset, context->dump_path);
		return;
	}

	context->dump_flush_tries++;
	if (context->dump_flush_tries > 299) {
		dev_err(&context->mhi_dev->dev,
			"EFS dump flush gave up after %u tries (%d), dropping %u bytes\n",
			context->dump_flush_tries, ret,
			context->dump_buf_offset);
		goto drop;
	}
	if (context->dump_flush_tries == 1)
		dev_info(&context->mhi_dev->dev,
			 "EFS dump held in memory (write failed %d), will retry until rootfs is up\n",
			 ret);
	queue_delayed_work(system_wq, &context->dump_flush_work,
			   msecs_to_jiffies(500));
	return;

drop:
	vfree(context->dump_buf);
	context->dump_buf = NULL;
	vfree(context->write_buf);
	context->write_buf = NULL;
	context->dump_buf_size = 0;
	context->dump_buf_offset = 0;
	context->dump_flush_pending = false;
	context->dump_flush_tries = 0;
}

static void sahara_start_region_read(struct sahara_context *context)
{
	bool powered = false, mission = false, mdm_ready = false;
	u32 size, entry_size, addr;
	u32 entries = context->dump_num_entries;
	u32 cur = context->dump_cur_entry;

	if (!crux_esoc_get_state(&powered, &mission, &mdm_ready) ||
	    !powered || !mdm_ready) {
		dev_warn(&context->mhi_dev->dev,
			 "[crux] link is down; aborting EFS dump\n");
		sahara_dump_write_file(context);
		sahara_dump_save_progress(context);
		context->dump_interrupted = true;
		if (ramdump_reconnect && context->dump_buf_offset)
			queue_delayed_work(system_wq,
				&context->dump_recover_work,
				msecs_to_jiffies(ramdump_reconnect_delay_s * 1000));
		context->is_dump_mode = false;
		context->dump_state = SAHARA_DUMP_IDLE;
		return;
	}

	while (cur < entries) {
		entry_size = le32_to_cpu(context->dump_entries[cur].length);
		if (!entry_size) {
			cur++;
			context->dump_cur_entry = cur;
			continue;
		}

		if (context->dump_resume_pending &&
		    entry_size > context->dump_region_received) {
			size = entry_size - context->dump_region_received;
			if (context->rx_size < size)
				size = context->rx_size;
			context->dump_resume_pending = false;
			sahara_send_memory_read(context,
				le32_to_cpu(context->dump_entries[cur].addr) +
				context->dump_region_received, size);
			return;
		}

		context->dump_resume_pending = false;
		context->dump_region_received = 0;
		size = entry_size;
		if (context->rx_size < size)
			size = context->rx_size;
		addr = le32_to_cpu(context->dump_entries[cur].addr);
		sahara_send_memory_read(context, addr, size);
		return;
	}

	dev_info(&context->mhi_dev->dev,
		 "%s complete: %u entries read (%u bytes), sending RESET\n",
		 ramdump_enable ? "ramdump" : "EFS dump", entries,
		 context->dump_buf_offset);

	if (context->dump_buf && context->dump_buf_offset) {
		u32 idx = context->dump_file_counter & 7;

		if (!ramdump_enable) {
			if (!sahara_dump_map_writeback(context, context->dump_path,
						      sizeof(context->dump_path)))
				snprintf(context->dump_path,
					 sizeof(context->dump_path),
					 "%sefs_dump_%u.bin",
					 "/var/lib/mhi-modem/efs/", idx);
		} else {
			snprintf(context->dump_path, sizeof(context->dump_path),
				 "%sramdump_%u.bin", ramdump_dir, idx);
		}

		context->dump_flush_pending = true;
		context->dump_flush_tries = 0;
		context->dump_interrupted = false;
		cancel_delayed_work(&context->dump_recover_work);
		context->dump_flush_keep = false;
		context->dump_partial_bytes = 0;
		context->dump_flush_len = 0;

		if (!sahara_dump_write_file(context)) {
			dev_info(&context->mhi_dev->dev,
				 "EFS dump saved: %s (%u bytes)\n",
				 context->dump_path, context->dump_buf_offset);
			vfree(context->dump_buf);
			context->dump_buf = NULL;
			context->dump_buf_size = 0;
			context->dump_buf_offset = 0;
			context->dump_flush_pending = false;
		} else {
			queue_delayed_work(system_wq,
					   &context->dump_flush_work, 0);
		}
	}

	context->is_dump_mode = false;
	context->dump_state = SAHARA_DUMP_IDLE;
	sahara_send_reset(context);
}

static void sahara_processing(struct work_struct *work)
{
	struct sahara_context *context = container_of(work,
		struct sahara_context, fw_work);
	struct mhi_sahara_dev *sahara = sahara_pipe(context);
	struct mhi_device *mhi_dev = context->mhi_dev;
	struct sahara_packet *pkt = context->rx;
	u32 cmd, pkt_len;

	if (!test_bit(MHI_SAHARA_KERNEL, &sahara->flags) ||
	    test_bit(MHI_SAHARA_REMOVING, &sahara->flags))
		return;

	cancel_delayed_work(&context->retry_work);

	if (context->is_bl)
		goto requeue;

	if (context->dump_state == SAHARA_DUMP_WAITING_TABLE) {
		u32 tab_len = context->dump_tab_len;
		u32 rx_len = context->rx_size;
		u32 entries, i, count;
		u64 total = 0;

		if (tab_len < rx_len)
			rx_len = tab_len;

		if (rx_len < 0x34) {
			dev_warn(&mhi_dev->dev,
				 "EFS dump table too small (%u bytes), going idle\n",
				 tab_len);
			context->is_dump_mode = false;
			context->dump_state = SAHARA_DUMP_IDLE;
			goto requeue;
		}

		entries = min_t(u32, rx_len / 0x34,
				SAHARA_MAX_DUMP_ENTRIES);
		memcpy(context->dump_entries, context->rx,
		       entries * sizeof(struct sahara_dump_table_entry));
		context->dump_num_entries = entries;
		context->dump_cur_entry = 0;

		for (i = 0; i < entries; i++) {
			u32 len = le32_to_cpu(context->dump_entries[i].length);

			dev_info(&mhi_dev->dev,
				 "EFS dump[%d]: addr=0x%x len=0x%x pref=%u \"%.20s\"\n",
				 i,
				 le32_to_cpu(context->dump_entries[i].addr),
				 len,
				 le32_to_cpu(context->dump_entries[i].save_pref),
				 context->dump_entries[i].filename);
			total += len;
		}

		if (ramdump_skip_mb) {
			u32 w = 0;

			for (i = 0; i < entries; i++) {
				u32 len = le32_to_cpu(context->dump_entries[i].length);

				if (len > ramdump_skip_mb * 0x100000U) {
					dev_warn(&mhi_dev->dev,
						 "[crux] A123: skip big entry %u bytes (> %u MB)\n",
						 len, ramdump_skip_mb);
					total -= len;
					continue;
				}
				if (w != i)
					context->dump_entries[w] = context->dump_entries[i];
				w++;
			}
			if (w != entries) {
				dev_info(&mhi_dev->dev,
					 "[crux] A123: range narrowed %u -> %u entries, %llu bytes\n",
					 entries, w, total);
				context->dump_num_entries = w;
				entries = w;
			}
		}

		if (ramdump_region && *ramdump_region) {
			unsigned long long ra = 0, rl = 0;

			if (sscanf(ramdump_region, "%llx:%llx", &ra, &rl) == 2 &&
			    entries < SAHARA_MAX_DUMP_ENTRIES && rl) {
				struct sahara_dump_table_entry *e =
					&context->dump_entries[entries];

				memset(e, 0, sizeof(*e));
				e->save_pref = cpu_to_le32(1);
				e->addr = cpu_to_le32((u32)ra);
				e->length = cpu_to_le32((u32)rl);
				memcpy(e->filename, "hostreq", sizeof("hostreq"));
				entries++;
				context->dump_num_entries = entries;
				if (entries != 1 && ramdump_region_first) {
					struct sahara_dump_table_entry tmp = *e;

					memmove(&context->dump_entries[1],
						&context->dump_entries[0],
						(entries - 1) * sizeof(*e));
					context->dump_entries[0] = tmp;
				}
				dev_info(&mhi_dev->dev,
					 "[crux] A117: host region 0x%llx+0x%llx appended (entries=%u total=%llu)\n",
					 ra, rl, entries, total + (u32)rl);
			} else {
				dev_warn(&mhi_dev->dev,
					 "[crux] A117: bad ramdump_region \"%s\" (want 0xADDR:0xLEN)\n",
					 ramdump_region);
			}
		}

		memset(context->dump_done, 0, sizeof(context->dump_done));
		memset(context->dump_sess, 0, sizeof(context->dump_sess));
		memset(context->dump_written, 0, sizeof(context->dump_written));
		context->dump_file_created = false;
		if (!sahara_dump_load_progress(context)) {
			context->dump_file_counter =
				(context->dump_file_counter + 1) & 7;
			context->dump_file_created = false;
			dev_info(&mhi_dev->dev,
				 "[crux] no resumable dump, starting fresh file %u\n",
				 context->dump_file_counter);
		}
		sahara_dump_prime_path(context);

		if (context->dump_flush_pending) {
			cancel_delayed_work_sync(&context->dump_flush_work);
			dev_warn(&mhi_dev->dev,
				 "previous EFS dump still pending, dropping %u bytes\n",
				 context->dump_buf_offset);
			context->dump_flush_pending = false;
			context->dump_flush_tries = 0;
		}
		vfree(context->dump_buf);
		context->dump_buf = NULL;
		context->dump_buf_size = 0;

		total = 0;
		for (i = 0; i < entries; i++)
			total += le32_to_cpu(context->dump_entries[i].length) -
				 context->dump_done[i];

		if (total && total <= (ramdump_enable ?
		    (u64)ramdump_max_mb * 0x100000U : 0x400000U)) {
			context->dump_buf = vmalloc(total);
			if (!context->dump_buf) {
				dev_warn(&mhi_dev->dev,
					 "Failed to alloc %llu byte dump buffer\n",
					 total);
			} else {
				context->dump_buf_size = total;
				if (ramdump_enable)
					dev_info(&mhi_dev->dev,
						 "ramdump: allocated %llu byte buffer (remaining)\n",
						 total);
			}
		} else if (total && total > (ramdump_enable ?
			   (u64)ramdump_max_mb * 0x100000U : 0x400000U)) {
			dev_warn(&mhi_dev->dev,
				 "dump too big (%llu > cap %llu), data skipped\n",
				 total, ramdump_enable ?
				 (u64)ramdump_max_mb * 0x100000U : 0x400000U);
		}

		context->dump_chunks = 0;
		context->dump_flush_len = 0;
		context->dump_primed = false;
		context->dump_flush_keep = false;
		context->dump_cur_entry = 0;
		context->dump_region_received = 0;

		for (i = 0; i < entries; i++) {
			if (context->dump_done[i] <
			    le32_to_cpu(context->dump_entries[i].length))
				break;
			context->dump_cur_entry = i + 1;
		}
		if (context->dump_cur_entry < entries) {
			u32 done = context->dump_done[context->dump_cur_entry];

			context->dump_region_received = done;
			context->dump_resume_pending = done != 0;
			if (done)
				dev_info(&mhi_dev->dev,
					 "[crux] resuming dump entry %u at 0x%x\n",
					 context->dump_cur_entry, done);
			context->dump_state = SAHARA_DUMP_WAITING_REGION;
			sahara_start_region_read(context);
		} else {
			dev_info(&mhi_dev->dev,
				 "[crux] dump already complete for %u entries\n",
				 entries);
			context->is_dump_mode = false;
			context->dump_state = SAHARA_DUMP_IDLE;
			sahara_send_reset(context);
		}
		goto requeue;
	}

	if (context->dump_state == SAHARA_DUMP_WAITING_REGION) {
		u32 idx = context->dump_cur_entry;
		u32 got;

		if (idx >= context->dump_num_entries)
			goto requeue;

		got = context->rx_size;
		if (context->last_rx_len < got)
			got = context->last_rx_len;

		sahara_dump_acc(context, context->rx, got);
		context->dump_region_received += got;

		if (context->dump_region_received <
		    le32_to_cpu(context->dump_entries[idx].length)) {
			u32 remaining = le32_to_cpu(context->dump_entries[idx].length) -
					context->dump_region_received;
			u32 chunk = min_t(u32, context->rx_size, remaining);

			sahara_send_memory_read(context,
				le32_to_cpu(context->dump_entries[idx].addr) +
				context->dump_region_received, chunk);
		} else {
			context->dump_cur_entry++;
			sahara_start_region_read(context);
		}
		goto requeue;
	}

	if (context->last_rx_len < 8)
		goto requeue;

	cmd = le32_to_cpu(pkt->cmd);
	pkt_len = le32_to_cpu(pkt->length);

	if (cmd == SAHARA_HELLO_CMD) {
		atomic_inc(&crux_sahara_hello_cnt);
		dev_info(&mhi_dev->dev,
			 "HELLO: version=%d compat=%d max_len=%d mode=%d\n",
			 le32_to_cpu(pkt->hello.version),
			 le32_to_cpu(pkt->hello.version_compat),
			 le32_to_cpu(pkt->hello.max_length),
			 le32_to_cpu(pkt->hello.mode));
		if (!le32_to_cpu(pkt->hello.mode))
			atomic_inc(&crux_sahara_img_req_cnt);

		if (pkt_len == 0x30) {
			if (le32_to_cpu(pkt->hello.version) == 2) {
				u32 mode = 0;

				memset(context->tx[0], 0, 0x30);
				context->tx[0]->cmd = cpu_to_le32(SAHARA_HELLO_RESP_CMD);
				context->tx[0]->length = cpu_to_le32(0x30);
				context->tx[0]->hello_resp.version = cpu_to_le32(2);
				context->tx[0]->hello_resp.version_compat = cpu_to_le32(2);
				context->tx[0]->hello_resp.status = cpu_to_le32(0);

				if (le32_to_cpu(pkt->hello.mode) == 2) {
					if (context->is_efs || efs_takeover) {
						mode = 2;
						context->is_dump_mode = true;
						dev_warn(&mhi_dev->dev,
							 "[crux] EFS memory-debug sync accepted (read table + regions, then RESET)\n");
					} else {
						context->is_dump_mode = false;
						dev_warn(&mhi_dev->dev,
							 "[crux] boot-phase HELLO mode=2 refused -> replied mode=0\n");
					}
				} else {
					context->is_dump_mode = false;
				}
				context->tx[0]->hello_resp.mode = cpu_to_le32(mode);

				if (mhi_queue_buf(mhi_dev, DMA_TO_DEVICE,
						  context->tx[0], 0x30, MHI_EOT))
					dev_err(&mhi_dev->dev,
						"Unable to send hello response\n");
			} else {
				dev_err(&mhi_dev->dev,
					"Unsupported hello version %d\n",
					le32_to_cpu(pkt->hello.version));
			}
		} else {
			dev_err(&mhi_dev->dev,
				"Malformed hello packet - length %d\n", pkt_len);
		}
	} else if (cmd == SAHARA_READ_DATA_CMD) {
		u32 image, offset, length;
		int ret;

		if (pkt_len != 0x14) {
			dev_err(&mhi_dev->dev,
				"Malformed read_data packet - length %d\n",
				pkt_len);
			goto requeue;
		}
		image = le32_to_cpu(pkt->read_data.image);
		offset = le32_to_cpu(pkt->read_data.offset);
		length = le32_to_cpu(pkt->read_data.length);
		ret = sahara_find_image(context, image);
		if (!ret) {
			if (offset < context->firmware->size &&
			    (u64)offset + length <= context->firmware->size) {
				context->xfer_offset = offset;
				context->xfer_remaining = length;
				context->xfer_bufs_pending = 0;
				sahara_send_batch(context);
			} else {
				dev_err(&mhi_dev->dev,
					"read_data out of bounds: offset=%d len=%d size=%zu\n",
					offset, length, context->firmware->size);
				sahara_send_reset(context);
			}
		} else {
			context->pending_64bit = false;
			context->pending_image = image;
			context->pending_offset = offset;
			context->pending_len = length;
			context->retry_count = 0;
			dev_info(&mhi_dev->dev,
				 "Firmware unavailable for image %u, scheduling retry\n",
				 image);
			queue_delayed_work(system_wq, &context->retry_work,
					   msecs_to_jiffies(1000));
		}
	} else if (cmd == SAHARA_READ_DATA64_CMD) {
		u64 image, offset, length;
		int ret;

		image = le64_to_cpu(pkt->read_data64.image);
		offset = le64_to_cpu(pkt->read_data64.offset);
		length = le64_to_cpu(pkt->read_data64.length);
		ret = sahara_find_image(context, (u32)image);
		if (!ret) {
			if ((u32)offset < context->firmware->size &&
			    (u32)offset + (u32)length <= context->firmware->size) {
				context->xfer_offset = (u32)offset;
				context->xfer_remaining = (u32)length;
				context->xfer_bufs_pending = 0;
				sahara_send_batch(context);
			} else {
				dev_err(&mhi_dev->dev,
					"read_data64 out of bounds: offset=%d len=%d size=%zu\n",
					(u32)offset, (u32)length,
					context->firmware->size);
				sahara_send_reset(context);
			}
		} else {
			context->pending_64bit = true;
			context->pending_image = (u32)image;
			context->pending_offset = (u32)offset;
			context->pending_len = (u32)length;
			context->retry_count = 0;
			dev_info(&mhi_dev->dev,
				 "Firmware unavailable for image %u, scheduling retry\n",
				 (u32)image);
			queue_delayed_work(system_wq, &context->retry_work,
					   msecs_to_jiffies(1000));
		}
	} else if (cmd == SAHARA_END_IMAGE_CMD) {
		dev_info(&mhi_dev->dev,
			 "END_OF_IMAGE: image=%d status=%d\n",
			 le32_to_cpu(pkt->end_of_image.image),
			 le32_to_cpu(pkt->end_of_image.status));
		if (pkt_len == 0x10) {
			sahara_put_firmware(context);
			if (!le32_to_cpu(pkt->end_of_image.status)) {
				context->tx[0]->cmd = cpu_to_le32(SAHARA_DONE_CMD);
				context->tx[0]->length = cpu_to_le32(8);
				if (mhi_queue_buf(mhi_dev, DMA_TO_DEVICE,
						  context->tx[0], 8, MHI_EOT))
					dev_err(&mhi_dev->dev,
						"Unable to send done\n");
			} else {
				dev_warn(&mhi_dev->dev,
					 "END_OF_IMAGE status=%d (non-zero), sending RESET to restart session\n",
					 le32_to_cpu(pkt->end_of_image.status));
				sahara_send_reset(context);
			}
		} else {
			dev_err(&mhi_dev->dev,
				"Malformed end_of_image - length %d\n", pkt_len);
		}
	} else if (cmd == SAHARA_DONE_RESP_CMD) {
		context->dl_state = SAHARA_DL_SWITCHING;
		dev_info(&mhi_dev->dev,
			 "SAHARA firmware download complete (state=%s)\n",
			 sahara_dl_state_name(context->dl_state));
		context->fw_session_done = true;
		atomic_inc(&crux_sahara_fw_done_cnt);
	} else if (cmd == SAHARA_CMD_READY_CMD) {
		memset(context->tx[0], 0, 12);
		context->tx[0]->cmd = cpu_to_le32(SAHARA_SWITCH_MODE_CMD);
		context->tx[0]->length = cpu_to_le32(12);
		if (mhi_queue_buf(mhi_dev, DMA_TO_DEVICE, context->tx[0], 12,
				  MHI_EOT))
			dev_err(&mhi_dev->dev,
				"Unable to send switch mode\n");
		else
			dev_info(&mhi_dev->dev,
				 "CMD_READY answered with SWITCH_MODE\n");
	} else if (cmd == SAHARA_MEMORY_DEBUG_CMD) {
		u32 tab_addr = le32_to_cpu(pkt->memory_debug.mem_table_addr);
		u32 tab_len = le32_to_cpu(pkt->memory_debug.mem_table_len);

		dev_info(&mhi_dev->dev,
			 "MEMORY_DEBUG: table_addr=0x%x table_len=0x%x\n",
			 tab_addr, tab_len);
		context->dump_tab_addr = tab_addr;
		context->dump_tab_len = tab_len;

		if (!context->is_efs && !context->is_dump_mode) {
			dev_warn(&mhi_dev->dev,
				 "Unexpected MEMORY_DEBUG on non-EFS channel, ignoring\n");
			goto requeue;
		}
		if (!tab_len) {
			dev_info(&mhi_dev->dev,
				 "EFS sync: empty dump table, going idle\n");
			context->is_dump_mode = false;
			goto requeue;
		}

		{
			bool powered = false, mission = false, mdm_ready = false;

			if (!crux_esoc_get_state(&powered, &mission, &mdm_ready) ||
			    !powered || !mdm_ready) {
				dev_warn(&mhi_dev->dev,
					 "[crux] link is down; skipping EFS dump (no endpoint MMIO)\n");
				context->is_dump_mode = false;
				context->dump_state = SAHARA_DUMP_IDLE;
				goto requeue;
			}
		}

		if (efs_dump_enable || ramdump_enable) {
			if (tab_len > SAHARA_DUMP_TABLE_MAX) {
				dev_warn(&mhi_dev->dev,
					 "EFS dump table too large (%u bytes), clamping\n",
					 tab_len);
				tab_len = SAHARA_DUMP_TABLE_MAX;
			}
			context->dump_state = SAHARA_DUMP_WAITING_TABLE;
			sahara_send_memory_read(context, tab_addr, tab_len);
		} else {
			bool reset = false;

			context->is_dump_mode = false;
			context->dump_state = SAHARA_DUMP_IDLE;
			if (!sahara_file_exists("/var/lib/crux/x50-no-boot-reset"))
				reset = efs_boot_reset ||
					sahara_file_exists("/var/lib/crux/x50-boot-reset");
			if (reset) {
				dev_info(&mhi_dev->dev,
					 "[crux] EFS dump disabled (on demand); releasing modem with RESET\n");
				sahara_send_reset(context);
			} else {
				dev_info(&mhi_dev->dev,
					 "[crux] EFS dump disabled; NOT sending RESET (success-case behavior), modem left to finish on its own\n");
			}
		}
	} else if (cmd == 8) {
		dev_warn(&mhi_dev->dev, "Device sent RESET_RESP\n");
	} else {
		dev_err(&mhi_dev->dev, "Unknown SAHARA command %d\n", cmd);
	}

requeue:
	if (context->rx && context->rx_size) {
		*(u32 *)context->rx = 0;
		if (!test_bit(MHI_SAHARA_KERNEL, &sahara->flags) ||
		    test_bit(MHI_SAHARA_REMOVING, &sahara->flags))
			return;
		if (mhi_queue_buf(mhi_dev, DMA_FROM_DEVICE, context->rx,
				  context->rx_size, MHI_EOT))
			dev_err(&mhi_dev->dev,
				"Unable to requeue rx buf\n");
	}
}

static void sahara_rescue_worker(struct work_struct *work)
{
	struct sahara_context *context = container_of(work,
		struct sahara_context, rescue_work);
	struct mhi_device *mhi_dev = context->mhi_dev;

	dev_err(&mhi_dev->dev,
		"==================================================================\n");
	dev_err(&mhi_dev->dev,
		"[crux RESCUE] %u nudge(s), Sahara HELLO=%d EE=%d\n",
		20, atomic_read(&crux_sahara_hello_cnt),
		mhi_get_exec_env(mhi_dev->mhi_cntrl));
	dev_err(&mhi_dev->dev,
		"[crux RESCUE]   1) modprobe mhi_userchan ; /dev/mhi_pipe_2\n");
	dev_err(&mhi_dev->dev,
		"[crux RESCUE]   2) systemd-run --unit=x50-sahara --collect python3 /root/x50mods/x50_sahara_loader.py --dev /dev/mhi_pipe_2 --sessions 12 --idle-timeout 15\n");
	dev_err(&mhi_dev->dev,
		"[crux RESCUE]   3) wait for mission mode\n");
	dev_err(&mhi_dev->dev,
		"==================================================================\n");

	device_release_driver(&mhi_dev->dev);
	device_attach(&mhi_dev->dev);
}

static void sahara_kernel_dl_xfer_cb(struct mhi_sahara_dev *sahara,
				     struct mhi_result *result)
{
	struct sahara_context *context = &sahara->ctx;
	struct mhi_device *mhi_dev = sahara->mhi_dev;
	u32 rlen;

	if (!test_bit(MHI_SAHARA_KERNEL, &sahara->flags) ||
	    test_bit(MHI_SAHARA_REMOVING, &sahara->flags))
		return;

	if (result->transaction_status) {
		/*
		 * Once the firmware session has completed, the modem is switching
		 * to mission and the SAHARA channels are being torn down.  Any
		 * completion status seen here belongs to that transition; it is not
		 * a download failure.  Only errors before dl_state reaches switching
		 * are real.
		 */
		if (context->dl_state == SAHARA_DL_SWITCHING) {
			dev_info(&mhi_dev->dev,
				 "DL xfer state=%s status=%d\n",
				 sahara_dl_state_name(context->dl_state),
				 result->transaction_status);
			return;
		}
		dev_err(&mhi_dev->dev,
			"DL xfer error: %d (state=%s)\n",
			result->transaction_status,
			sahara_dl_state_name(context->dl_state));
		return;
	}

	rlen = min_t(u32, (u32)result->bytes_xferd, context->rx_size);

	if (context->write_pending) {
		u32 room = context->write_total - context->write_received;
		u32 take = min_t(u32, (u32)result->bytes_xferd, room);

		if (result->buf_addr && result->bytes_xferd) {
			memcpy(context->write_buf + context->write_received,
			       result->buf_addr, take);
			context->write_received += take;
			if (context->write_received >= context->write_total) {
				struct file *f;
				loff_t pos = context->write_offset;
				ssize_t written;

				f = filp_open(context->write_path,
					      O_WRONLY | O_CREAT, 0644);
				if (!IS_ERR(f)) {
					written = kernel_write(f, context->write_buf,
							       context->write_received,
							       &pos);
					filp_close(f, NULL);
					if (written != context->write_received)
						dev_err(&mhi_dev->dev,
							"WRITE_DATA: store %s failed %d (%u bytes)\n",
							context->write_path,
							(int)written,
							context->write_received);
					else
						dev_info(&mhi_dev->dev,
							 "WRITE_DATA: image %u offset %u %u bytes saved to %s\n",
							 context->write_image,
							 context->write_offset,
							 context->write_received,
							 context->write_path);
				} else {
					dev_err(&mhi_dev->dev,
						"WRITE_DATA: store %s failed %ld (%u bytes)\n",
						context->write_path,
						PTR_ERR(f),
						context->write_received);
				}
				context->write_received = 0;
				context->write_total = 0;
				context->write_pending = false;
			}
		}
		sahara_kernel_requeue_rx(context);
		return;
	}

	if (context->write_buf && result->buf_addr &&
	    result->bytes_xferd > 0x13 &&
	    le32_to_cpu(*(__le32 *)result->buf_addr) == SAHARA_WRITE_DATA_CMD) {
		struct sahara_packet *p = result->buf_addr;
		u32 image = le32_to_cpu(p->read_data.image);
		u32 offset = le32_to_cpu(p->read_data.offset);
		u32 len = le32_to_cpu(p->read_data.length);

		dev_info(&mhi_dev->dev,
			 "WRITE_DATA: image=%u offset=%u len=%u\n",
			 image, offset, len);
		if (len && len <= SAHARA_EFS_WRITEBACK_MAX) {
			snprintf(context->write_path,
				 sizeof(context->write_path),
				 "%simage%u.bin",
				 "/var/lib/mhi-modem/efs/writeback/", image);
			context->write_image = image;
			context->write_offset = offset;
			context->write_received = 0;
			context->write_total = len;
			context->write_pending = true;
		} else {
			dev_warn(&mhi_dev->dev,
				 "WRITE_DATA rejected: len=%u (cap %u)\n",
				 len, SAHARA_EFS_WRITEBACK_MAX);
		}
		sahara_kernel_requeue_rx(context);
		return;
	}

	context->last_rx_len = rlen;
	context->last_rx_jiffies = jiffies;

	if (context->dump_state == SAHARA_DUMP_WAITING_REGION &&
	    context->dump_buf) {
		u32 cur = context->dump_cur_entry;

		if (cur < context->dump_num_entries) {
			u32 total = le32_to_cpu(context->dump_entries[cur].length);

			if (rlen + context->dump_region_received < total) {
				u32 addr, remaining, chunk;

				if (!context->dump_primed) {
					sahara_dump_prime_path(context);
					context->dump_primed = true;
				}
				sahara_dump_acc(context, result->buf_addr, rlen);
				context->dump_region_received += rlen;
				context->dump_chunks++;
				if (context->dump_buf_offset >
				    context->dump_partial_bytes + 0xfffff) {
					context->dump_partial_bytes =
						context->dump_buf_offset;
					context->dump_flush_len =
						context->dump_buf_offset;
					context->dump_flush_keep = true;
					context->dump_flush_pending = true;
					context->dump_flush_tries = 0;
					queue_delayed_work(system_wq,
						&context->dump_flush_work, 0);
				}
				if ((context->dump_chunks & 0x3f) == 1)
					dev_info(&mhi_dev->dev,
						 "ramdump: %u chunks, %u bytes (entry %u/%u)\n",
						 context->dump_chunks,
						 context->dump_buf_offset,
						 context->dump_cur_entry,
						 context->dump_num_entries);
				remaining = total - context->dump_region_received;
				chunk = min_t(u32, context->rx_size, remaining);
				addr = le32_to_cpu(context->dump_entries[cur].addr) +
				       context->dump_region_received;
				sahara_send_memory_read(context, addr, chunk);
				sahara_kernel_requeue_rx(context);
				return;
			}
		}
	} else if (!context->is_dump_mode && result->buf_addr &&
		   result->bytes_xferd >= 8) {
		dev_info(&mhi_dev->dev,
			 "DL xfer cb: state=%s bytes=%zu cmd=0x%x\n",
			 sahara_dl_state_name(context->dl_state),
			 result->bytes_xferd,
			 le32_to_cpu(*(__le32 *)result->buf_addr));
	}

	queue_work(system_wq, &context->fw_work);
}

static void sahara_kernel_ul_xfer_cb(struct mhi_sahara_dev *sahara,
				     struct mhi_result *result)
{
	struct sahara_context *context = &sahara->ctx;

	if (result->transaction_status)
		dev_warn_ratelimited(&sahara->mhi_dev->dev,
				     "SAHARA UL xfer error: %d\n",
				     result->transaction_status);

	if (context->xfer_bufs_pending > 0)
		context->xfer_bufs_pending--;
	if (!context->xfer_bufs_pending && context->xfer_remaining &&
	    test_bit(MHI_SAHARA_KERNEL, &sahara->flags))
		sahara_send_batch(context);
}

static void mhi_sahara_kernel_stop(struct mhi_sahara_dev *sahara)
{
	struct sahara_context *context = &sahara->ctx;

	clear_bit(MHI_SAHARA_KERNEL, &sahara->flags);
	clear_bit(MHI_SAHARA_RX_REFILL, &sahara->flags);

	cancel_delayed_work_sync(&sahara->event_poll);
	cancel_delayed_work_sync(&context->poll_work);
	cancel_delayed_work_sync(&context->retry_work);
	cancel_delayed_work_sync(&context->dump_flush_work);
	cancel_delayed_work_sync(&context->dump_recover_work);
	cancel_work_sync(&context->fw_work);
	if (current_work() != &context->rescue_work)
		cancel_work_sync(&context->rescue_work);

	vfree(context->dump_buf);
	context->dump_buf = NULL;
	context->dump_buf_size = 0;
	context->dump_buf_offset = 0;
	vfree(context->write_buf);
	context->write_buf = NULL;
	context->write_pending = false;
	sahara_put_firmware(context);

	mutex_lock(&sahara->state_lock);
	if (test_bit(MHI_SAHARA_PREPARED, &sahara->flags)) {
		mhi_unprepare_from_transfer(sahara->mhi_dev);
		clear_bit(MHI_SAHARA_PREPARED, &sahara->flags);
	}
	mutex_unlock(&sahara->state_lock);
}

static int mhi_sahara_kernel_start(struct mhi_sahara_dev *sahara)
{
	struct mhi_device *mhi_dev = sahara->mhi_dev;
	struct sahara_context *context = &sahara->ctx;
	int i, ret;

	if (!sahara_kernel_fw || !sahara->is_sahara || sahara_rescue_mode)
		return 0;

	context->mhi_dev = mhi_dev;
	context->image_table = sdx50m_image_table;
	context->table_size = ARRAY_SIZE(sdx50m_image_table);
	context->active_image_id = 0xffffffff;
	context->last_ee = MHI_EE_MAX;
	context->dl_state = SAHARA_DL_LOADING;
	context->rx_size = (sahara_rx_kb < 4 || sahara_rx_kb > 64) ?
			   0xfff0 : sahara_rx_kb << 10;

	for (i = 0; i < 9; i++) {
		context->tx[i] = kmalloc(0xffff, GFP_KERNEL);
		if (!context->tx[i]) {
			ret = -ENOMEM;
			goto err_free;
		}
	}
	context->rx = kmalloc(context->rx_size, GFP_KERNEL);
	if (!context->rx) {
		ret = -ENOMEM;
		goto err_free;
	}

	set_bit(MHI_SAHARA_KERNEL, &sahara->flags);

	ret = mhi_prepare_for_transfer(mhi_dev);
	if (ret) {
		dev_warn(&mhi_dev->dev,
			 "Kernel SAHARA prepare failed, keeping userspace pipe: %d\n",
			 ret);
		goto err_free;
	}
	set_bit(MHI_SAHARA_PREPARED, &sahara->flags);

	ret = mhi_queue_buf(mhi_dev, DMA_FROM_DEVICE, context->rx,
			    context->rx_size, MHI_EOT);
	if (ret) {
		dev_warn(&mhi_dev->dev,
			 "Kernel SAHARA queue rx failed, keeping userspace pipe: %d\n",
			 ret);
		mhi_unprepare_from_transfer(mhi_dev);
		clear_bit(MHI_SAHARA_PREPARED, &sahara->flags);
		goto err_free;
	}

	set_bit(MHI_SAHARA_RX_REFILL, &sahara->flags);
	schedule_delayed_work(&sahara->event_poll,
			      msecs_to_jiffies(MHI_SAHARA_EVENT_POLL_MS));
	queue_delayed_work(system_wq, &context->poll_work,
			   msecs_to_jiffies(50));

	dev_info(&mhi_dev->dev,
		 "SAHARA kernel firmware loader started (state=%s, rx=%u, image_table=%zu)\n",
		 sahara_dl_state_name(context->dl_state),
		 context->rx_size, ARRAY_SIZE(sdx50m_image_table));
	return 0;

err_free:
	clear_bit(MHI_SAHARA_KERNEL, &sahara->flags);
	for (i = 0; i < 9; i++) {
		kfree(context->tx[i]);
		context->tx[i] = NULL;
	}
	kfree(context->rx);
	context->rx = NULL;
	return ret;
}

static void mhi_sahara_ul_xfer_cb(struct mhi_device *mhi_dev,
				  struct mhi_result *result)
{
	struct mhi_sahara_dev *sahara = dev_get_drvdata(&mhi_dev->dev);
	struct mhi_sahara_buf *txbuf;
	bool schedule_restart;
	unsigned int restart_delay_ms;
	unsigned int rx_seq;
	u32 cmd;
	int i;

	if (sahara->ctx.tx[0]) {
		for (i = 0; i < 9; i++) {
			if (result->buf_addr == (void *)sahara->ctx.tx[i]) {
				sahara_kernel_ul_xfer_cb(sahara, result);
				return;
			}
		}
	}

	txbuf = mhi_sahara_buf_from_data(result->buf_addr);
	schedule_restart = txbuf->restart_after_completion;
	restart_delay_ms = txbuf->restart_delay_ms;
	rx_seq = txbuf->rx_seq;
	cmd = txbuf->cmd;
	kfree(txbuf);
	atomic_inc(&sahara->tx_seq);
	wake_up_interruptible(&sahara->write_wq);

	if (!sahara->is_sahara)
		return;

	if (mhi_sahara_restart_idle_only &&
	    atomic_read(&sahara->rx_seq) != rx_seq)
		schedule_restart = false;

	if (!result->transaction_status && schedule_restart && restart_delay_ms &&
	    test_bit(MHI_SAHARA_OPEN, &sahara->flags) &&
	    test_bit(MHI_SAHARA_RX_REFILL, &sahara->flags)) {
		dev_info(&mhi_dev->dev,
			 "Scheduling SDX55M SAHARA pipe restart after UL cmd=%u delay_ms=%u\n",
			 cmd, restart_delay_ms);
		mod_delayed_work(system_wq, &sahara->sahara_restart,
				 msecs_to_jiffies(restart_delay_ms));
	}
}

static void mhi_sahara_dl_xfer_cb(struct mhi_device *mhi_dev,
				  struct mhi_result *result)
{
	struct mhi_sahara_dev *sahara = dev_get_drvdata(&mhi_dev->dev);
	struct mhi_sahara_buf *rxbuf;
	unsigned long flags;
	bool raw_rx = false;
	u32 cmd;

	if (sahara->ctx.rx && result->buf_addr == sahara->ctx.rx) {
		sahara_kernel_dl_xfer_cb(sahara, result);
		return;
	}

	rxbuf = mhi_sahara_buf_from_data(result->buf_addr);
	rxbuf->len = result->bytes_xferd;
	rxbuf->pos = 0;

	if (result->transaction_status &&
	    result->transaction_status != -EOVERFLOW)
		goto drop;

	if (!test_bit(MHI_SAHARA_OPEN, &sahara->flags) ||
	    test_bit(MHI_SAHARA_REMOVING, &sahara->flags))
		goto drop;

	if (sahara->raw_rx_remaining) {
		size_t raw_len = min_t(size_t, rxbuf->len,
				       sahara->raw_rx_remaining);

		raw_rx = true;
		cmd = 0;
		sahara->raw_rx_remaining -= raw_len;
		if (raw_len != rxbuf->len) {
			dev_dbg(&mhi_dev->dev,
				"Trimming SAHARA raw command DL len=%zu expected=%zu\n",
				rxbuf->len, raw_len);
			rxbuf->len = raw_len;
		}
		if (!rxbuf->len)
			goto drop_refill;
		goto accept;
	}

	if (!mhi_sahara_rx_valid(rxbuf, rxbuf->len)) {
		dev_dbg(&mhi_dev->dev,
			"Dropping invalid SAHARA pipe DL packet len=%zu status=%d\n",
			rxbuf->len, result->transaction_status);
		goto drop_refill;
	}

	cmd = get_unaligned_le32(rxbuf->data);
	if (cmd == SAHARA_CMD_EXEC_RESP_CMD && rxbuf->len >= 16) {
		sahara->raw_rx_remaining = get_unaligned_le32(rxbuf->data + 12);
		if (sahara->raw_rx_remaining)
			dev_dbg(&mhi_dev->dev,
				"Expecting SAHARA raw command DL bytes=%zu\n",
				sahara->raw_rx_remaining);
	}

accept:
	atomic_inc(&sahara->rx_seq);

	if ((cmd != SAHARA_HELLO_CMD || mhi_sahara_cancel_restart_on_hello) &&
	    (cmd != SAHARA_DONE_RESP_CMD ||
	     mhi_sahara_cancel_restart_on_done_resp) &&
	    cancel_delayed_work(&sahara->sahara_restart))
		dev_info(&mhi_dev->dev,
			 "Canceled pending SDX55M SAHARA pipe restart after DL packet\n");

	if (raw_rx)
		dev_dbg(&mhi_dev->dev,
			"Forwarding SAHARA raw command DL len=%zu remaining=%zu\n",
			rxbuf->len, sahara->raw_rx_remaining);

	spin_lock_irqsave(&sahara->rx_lock, flags);
	list_add_tail(&rxbuf->node, &sahara->rx_ready);
	sahara->rx_ready_count++;
	spin_unlock_irqrestore(&sahara->rx_lock, flags);

	wake_up_interruptible(&sahara->read_wq);
	mhi_sahara_rx_budget_inc(sahara);
	return;

drop_refill:
	kfree(rxbuf);
	mhi_sahara_rx_budget_inc(sahara);
	return;

drop:
	kfree(rxbuf);
}

static int mhi_sahara_probe(struct mhi_device *mhi_dev,
			    const struct mhi_device_id *id)
{
	struct mhi_sahara_dev *sahara;
	int ret;
	bool is_efs;
	bool is_bl;

	if (!strcmp(mhi_dev->name, "EFS") && !efs_takeover) {
		dev_info(&mhi_dev->dev,
			 "[crux A157] EFS channel -> userspace responder (mhi_userchan /dev/mhi_pipe_10), refusing bind\n");
		return -ENODEV;
	}
	is_efs = !strcmp(mhi_dev->name, "EFS");
	is_bl = !strcmp(mhi_dev->name, "BL");
	if (sahara_rescue_mode && !is_bl && !is_efs) {
		dev_warn(&mhi_dev->dev,
			 "[crux RESCUE] rescue mode active, refusing SAHARA/EFS bind (use /dev/mhi_pipe_2)\n");
		return -ENODEV;
	}

	sahara = kzalloc_obj(*sahara, GFP_KERNEL);
	if (!sahara)
		return -ENOMEM;

	sahara->mhi_dev = mhi_dev;
	mutex_init(&sahara->state_lock);
	mutex_init(&sahara->read_lock);
	mutex_init(&sahara->tx_lock);
	spin_lock_init(&sahara->rx_lock);
	INIT_LIST_HEAD(&sahara->rx_ready);
	init_waitqueue_head(&sahara->read_wq);
	init_waitqueue_head(&sahara->write_wq);
	INIT_WORK(&sahara->rx_refill, mhi_sahara_refill_work);
	INIT_DELAYED_WORK(&sahara->event_poll, mhi_sahara_event_poll_work);
	INIT_DELAYED_WORK(&sahara->sahara_restart, mhi_sahara_restart_work);
	INIT_WORK(&sahara->ctx.fw_work, sahara_processing);
	INIT_DELAYED_WORK(&sahara->ctx.retry_work, sahara_retry_worker);
	INIT_DELAYED_WORK(&sahara->ctx.poll_work, sahara_poll_events);
	INIT_DELAYED_WORK(&sahara->ctx.dump_flush_work, sahara_dump_flush_work);
	INIT_DELAYED_WORK(&sahara->ctx.dump_recover_work,
			  sahara_dump_recover_work);
	INIT_WORK(&sahara->ctx.rescue_work, sahara_rescue_worker);

	if (!mhi_sahara_is_sdx55m(sahara)) {
		ret = -ENODEV;
		goto err_free;
	}

	sahara->is_sahara = !strcmp(mhi_dev->name, "SAHARA");
	sahara->ctx.is_efs = is_efs;
	sahara->ctx.is_bl = is_bl;
	sahara->miscdev.minor = MISC_DYNAMIC_MINOR;
	sahara->miscdev.name = mhi_sdx55m_pipe_name(mhi_dev);
	sahara->miscdev.fops = &mhi_sahara_fops;
	sahara->miscdev.parent = &mhi_dev->dev;
	sahara->miscdev.mode = 0600;

	dev_set_drvdata(&mhi_dev->dev, sahara);

	if (sahara->is_sahara) {
		mutex_lock(&mhi_sahara_dump_lock);
		mhi_sahara_dump_dev = sahara;
		mutex_unlock(&mhi_sahara_dump_lock);
	}

	dev_info(&mhi_dev->dev, "kernel %s channel ready (no user pipe)\n",
		 mhi_dev->name);

	ret = mhi_sahara_kernel_start(sahara);
	if (ret) {
		dev_warn(&mhi_dev->dev,
			 "Kernel SAHARA loader unavailable (%d); userspace pipe remains\n",
			 ret);
		ret = 0;
	} else if (test_bit(MHI_SAHARA_KERNEL, &sahara->flags)) {
		dev_info(&mhi_dev->dev,
			 "%s channel probed (ch DL=%d UL=%d)\n",
			 mhi_dev->name, mhi_dev->dl_chan_id, mhi_dev->ul_chan_id);
	}
	return ret;

err_free:
	kfree(sahara);
	return ret;
}

static void mhi_sahara_remove(struct mhi_device *mhi_dev)
{
	struct mhi_sahara_dev *sahara = dev_get_drvdata(&mhi_dev->dev);
	int i;

	mutex_lock(&mhi_sahara_dump_lock);
	if (mhi_sahara_dump_dev == sahara)
		mhi_sahara_dump_dev = NULL;
	mutex_unlock(&mhi_sahara_dump_lock);

	set_bit(MHI_SAHARA_REMOVING, &sahara->flags);
	clear_bit(MHI_SAHARA_OPEN, &sahara->flags);
	clear_bit(MHI_SAHARA_RX_REFILL, &sahara->flags);
	wake_up_interruptible(&sahara->read_wq);
	wake_up_interruptible(&sahara->write_wq);

	mhi_sahara_kernel_stop(sahara);

	cancel_delayed_work_sync(&sahara->sahara_restart);
	cancel_delayed_work_sync(&sahara->event_poll);
	cancel_work_sync(&sahara->rx_refill);

	mutex_lock(&sahara->state_lock);
	if (test_bit(MHI_SAHARA_PREPARED, &sahara->flags)) {
		mhi_unprepare_from_transfer(mhi_dev);
		clear_bit(MHI_SAHARA_PREPARED, &sahara->flags);
	}
	mutex_unlock(&sahara->state_lock);

	mhi_sahara_purge_ready(sahara);
	for (i = 0; i < 9; i++) {
		kfree(sahara->ctx.tx[i]);
		sahara->ctx.tx[i] = NULL;
	}
	kfree(sahara->ctx.rx);
	sahara->ctx.rx = NULL;
	dev_set_drvdata(&mhi_dev->dev, NULL);
	kfree(sahara);
}

static const struct mhi_device_id mhi_sahara_match_table[] = {
	{ .chan = "SAHARA" },
	{ .chan = "BL" },
	{ .chan = "EFS" },
	{}
};
MODULE_DEVICE_TABLE(mhi, mhi_sahara_match_table);

static struct mhi_driver mhi_sahara_driver = {
	.id_table = mhi_sahara_match_table,
	.probe = mhi_sahara_probe,
	.remove = mhi_sahara_remove,
	.ul_xfer_cb = mhi_sahara_ul_xfer_cb,
	.dl_xfer_cb = mhi_sahara_dl_xfer_cb,
	.driver = {
		.name = "mhi_sahara_sdx50m",
	},
};
module_mhi_driver(mhi_sahara_driver);

MODULE_LICENSE("GPL v2");
MODULE_DESCRIPTION("MHI SAHARA pipe driver for SDX50M image loading");
