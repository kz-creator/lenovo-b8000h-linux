// SPDX-License-Identifier: GPL-2.0
/*
 * MT6589/MT8125 vendor Vcodec ABI port for Linux 7.1.
 *
 * The proprietary decoder library programs VDEC registers through mmap(); the
 * kernel side serializes the block, powers/clocks it, supplies coherent memory
 * and waits for IRQ 172.  Encoder support is deliberately not enabled here.
 */
#include <linux/atomic.h>
#include <linux/cdev.h>
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/cpu.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/fs.h>
#include <linux/interrupt.h>
#include <linux/irq.h>
#include <linux/irqdomain.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/list.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/semaphore.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>
#include <linux/sizes.h>
#include <linux/uaccess.h>
#include <linux/wait.h>

#include <dt-bindings/clock/mediatek,mt6589-clk.h>

#include "b8k_vcodec.h"

#define VCODEC_NAME             "Vcodec"
#define VCODEC_MAJOR            160

#define MT6589_SPM_BASE         0x10006000
#define MT6589_SPM_SIZE         0x1000
#define MT6589_SMI_AO_BASE      0x1000e000
#define MT6589_SMI_AO_SIZE      0x1000
#define MT6589_VDEC_GCON_BASE   0x16000000
#define MT6589_VDEC_GCON_SIZE   0x1000
#define MT6589_VDEC_BASE        0x16020000
#define MT6589_VDEC_SIZE        0x10000
/*
 * Vendor MT_VDEC_IRQ_ID = GIC_PRIVATE_SIGNALS(32) + 140, i.e. SPI 140, level high.  The hardware number of the
 * mtk-sysirq domain on this kernel is the SPI number (DSI shows as "MT_SYSIRQ 172" = vendor 32 + 172), and Linux
 * virq numbers are handed out dynamically: 172 + 32 is NOT a Linux irq number here, the line is mapped in probe.
 */
#define MT6589_VDEC_SPI         140

#define SPM_POWERON_CONFIG_SET  0x000
#define SPM_VDE_PWR_CON         0x210
#define SPM_PWR_STATUS          0x60c
#define SPM_PWR_STATUS_S        0x610
#define SPM_PROJECT_CODE        0x0b16
#define VDE_PWR_STA_MASK        BIT(8)
#define PWR_RST_B               BIT(0)
#define PWR_ISO                 BIT(1)
#define PWR_ON                  BIT(2)
#define PWR_ON_S                BIT(3)
#define PWR_CLK_DIS             BIT(4)
#define SRAM_PDN                GENMASK(11, 8)
#define VDE_SRAM_ACK            BIT(12)

#define VDEC_CKEN_SET           0x000
#define VDEC_CKEN_CLR           0x004
#define SMI_LARB1_CKEN_SET      0x008
#define SMI_LARB1_CKEN_CLR      0x00c
#define VDEC_MISC_INT_STATUS    0x0a4
#define SMI_SECUR_CON_1         0x5c4
#define SMI_SECUR_CON_2         0x5c8
#define VDEC_M4U_VIRTUAL_10_15  (BIT(11) | BIT(15) | BIT(19) | BIT(23) | \
				 BIT(27) | BIT(31))
#define VDEC_M4U_VIRTUAL_16     BIT(3)

struct b8k_dma_buffer {
	struct list_head node;
	void *cpu;
	dma_addr_t dma;
	size_t size;
	bool cached;			/* alloc_pages_exact + streaming mapping (cacheable for the CPU) instead of coherent DMA */
};

struct b8k_file {
	struct list_head buffers;
	struct mutex buffers_lock;
};

struct b8k_vcodec {
	struct device *dev;
	void __iomem *spm;
	void __iomem *smi_ao;
	void __iomem *gcon;
	void __iomem *vdec;
	int irq;
	dev_t devt;
	struct cdev cdev;
	struct class *class;
	struct device *char_dev;

	struct semaphore hw_sem;
	struct mutex state_lock;
	wait_queue_head_t hw_wait;
	wait_queue_head_t isr_wait;
	bool owned;
	bool irq_enabled;
	pid_t owner_tgid;
	u32 owner_handle;
	u32 isr_sequence;
	u32 isr_consumed;
	u32 smi_sec1_saved;
	u32 smi_sec2_saved;
	bool smi_saved;
	struct clk *clk_vde, *clk_smi;		/* vdec0_vde and vdec1_smi gates of the vdecsys provider */
	atomic_t dec_emi_users;
	atomic_t enc_emi_users;
};

static struct b8k_vcodec *vcodec;
static struct platform_device *vcodec_pdev;

static const struct resource vcodec_resources[] = {
	DEFINE_RES_MEM_NAMED(MT6589_SPM_BASE, MT6589_SPM_SIZE, "spm"),
	DEFINE_RES_MEM_NAMED(MT6589_SMI_AO_BASE, MT6589_SMI_AO_SIZE, "smi-ao"),
	DEFINE_RES_MEM_NAMED(MT6589_VDEC_GCON_BASE, MT6589_VDEC_GCON_SIZE,
			     "vdec-gcon"),
	DEFINE_RES_MEM_NAMED(MT6589_VDEC_BASE, MT6589_VDEC_SIZE, "vdec"),
};

static inline void b8k_sync_writel(u32 value, void __iomem *addr)
{
	writel(value, addr);
	/* MT6589 mt_reg_sync_writel() finished with a readback. */
	readl(addr);
}

/* A clock of a provider that has no consumer entry for this self-registered device: ask the provider node directly. */
static struct clk *b8k_provider_clk(const char *compatible, unsigned int id)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, compatible);
	struct of_phandle_args spec = { .args_count = 1, .args = { id } };
	struct clk *clk;

	if (!np)
		return ERR_PTR(-ENODEV);
	spec.np = np;
	clk = of_clk_get_from_provider(&spec);
	of_node_put(np);
	return clk;
}

static void b8k_clk_put(void *clk)
{
	clk_put(clk);
}

static int b8k_vdec_power_on(struct b8k_vcodec *d)
{
	u32 val;
	int ret;

	/* Unlock SPM register writes, matching the vendor mt_spm code. */
	b8k_sync_writel((SPM_PROJECT_CODE << 16) | 1,
			d->spm + SPM_POWERON_CONFIG_SET);

	if ((readl(d->spm + SPM_PWR_STATUS) & VDE_PWR_STA_MASK) !=
	    VDE_PWR_STA_MASK ||
	    (readl(d->spm + SPM_PWR_STATUS_S) & VDE_PWR_STA_MASK) !=
	    VDE_PWR_STA_MASK) {
		val = readl(d->spm + SPM_VDE_PWR_CON) | PWR_ON;
		b8k_sync_writel(val, d->spm + SPM_VDE_PWR_CON);
		b8k_sync_writel(val | PWR_ON_S, d->spm + SPM_VDE_PWR_CON);

		ret = readl_poll_timeout(d->spm + SPM_PWR_STATUS, val,
					 (val & VDE_PWR_STA_MASK), 1, 10000);
		if (ret)
			return ret;
		ret = readl_poll_timeout(d->spm + SPM_PWR_STATUS_S, val,
					 (val & VDE_PWR_STA_MASK), 1, 10000);
		if (ret)
			return ret;
	}

	val = readl(d->spm + SPM_VDE_PWR_CON);
	val &= ~(PWR_CLK_DIS | PWR_ISO);
	val |= PWR_RST_B;
	b8k_sync_writel(val, d->spm + SPM_VDE_PWR_CON);
	b8k_sync_writel(val & ~SRAM_PDN, d->spm + SPM_VDE_PWR_CON);
	ret = readl_poll_timeout(d->spm + SPM_VDE_PWR_CON, val,
				 !(val & VDE_SRAM_ACK), 1, 10000);
	if (ret)
		return ret;

	/*
	 * The gates go through the clock framework, not raw GCON writes: it also switches on their parents (vdec_sel and
	 * smi_sel in TOPCKGEN), which the kernel turns off at boot as unused.  The raw writes opened only the leaf gate and
	 * the block then read as zeros: the vendor library reported "bVDecIsVLDFetchOk() clock is off" and gave up.
	 */
	ret = clk_prepare_enable(d->clk_smi);
	if (ret)
		return ret;
	ret = clk_prepare_enable(d->clk_vde);
	if (ret) {
		clk_disable_unprepare(d->clk_smi);
		return ret;
	}

	/*
	 * M4U ports 10..16 are the seven VDEC clients.  Clear only their
	 * Virtuality bits, leaving security/domain fields and every other SMI
	 * client untouched.  Hardware then consumes the coherent physical/DMA
	 * addresses returned by VCODEC_ALLOC_NON_CACHE_BUFFER.
	 */
	val = readl(d->smi_ao + SMI_SECUR_CON_1);
	d->smi_sec1_saved = val;
	b8k_sync_writel(val & ~VDEC_M4U_VIRTUAL_10_15,
			d->smi_ao + SMI_SECUR_CON_1);
	val = readl(d->smi_ao + SMI_SECUR_CON_2);
	d->smi_sec2_saved = val;
	b8k_sync_writel(val & ~VDEC_M4U_VIRTUAL_16,
			d->smi_ao + SMI_SECUR_CON_2);
	d->smi_saved = true;
	return 0;
}

static void b8k_vdec_power_off(struct b8k_vcodec *d)
{
	u32 val;

	/* Gate first; the bounded stage-1 driver does not power down VDE MTCMOS. */
	clk_disable_unprepare(d->clk_vde);
	clk_disable_unprepare(d->clk_smi);
	if (d->smi_saved) {
		val = readl(d->smi_ao + SMI_SECUR_CON_1);
		val = (val & ~VDEC_M4U_VIRTUAL_10_15) |
			(d->smi_sec1_saved & VDEC_M4U_VIRTUAL_10_15);
		b8k_sync_writel(val, d->smi_ao + SMI_SECUR_CON_1);
		val = readl(d->smi_ao + SMI_SECUR_CON_2);
		val = (val & ~VDEC_M4U_VIRTUAL_16) |
			(d->smi_sec2_saved & VDEC_M4U_VIRTUAL_16);
		b8k_sync_writel(val, d->smi_ao + SMI_SECUR_CON_2);
		d->smi_saved = false;
	}

	/* Preserve a domain which boot firmware or another consumer left on. */
	val = readl(d->spm + SPM_VDE_PWR_CON);
	dev_dbg(d->dev, "VDE gated, power register remains %#x\n", val);
}

static irqreturn_t b8k_vdec_irq(int irq, void *data)
{
	struct b8k_vcodec *d = data;
	u32 status;

	status = readl(d->vdec + VDEC_MISC_INT_STATUS);
	if (!(status & BIT(16)))
		return IRQ_NONE;

	/* Vendor acknowledge sequence: set bits 0+4, then clear bit 4. */
	b8k_sync_writel(status | BIT(0) | BIT(4),
			d->vdec + VDEC_MISC_INT_STATUS);
	b8k_sync_writel((status | BIT(0)) & ~BIT(4),
			d->vdec + VDEC_MISC_INT_STATUS);

	WRITE_ONCE(d->isr_sequence, d->isr_sequence + 1);
	wake_up_interruptible(&d->isr_wait);
	return IRQ_HANDLED;
}

static int b8k_open(struct inode *inode, struct file *file)
{
	struct b8k_file *ctx;

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;
	INIT_LIST_HEAD(&ctx->buffers);
	mutex_init(&ctx->buffers_lock);
	file->private_data = ctx;
	return 0;
}

static void b8k_release_owner(struct b8k_vcodec *d)
{
	mutex_lock(&d->state_lock);
	if (d->owned && d->owner_tgid == task_tgid_nr(current)) {
		if (d->irq_enabled) {
			disable_irq(d->irq);
			d->irq_enabled = false;
		}
		b8k_vdec_power_off(d);
		d->owned = false;
		d->owner_tgid = 0;
		d->owner_handle = 0;
		up(&d->hw_sem);
		wake_up_interruptible(&d->hw_wait);
	}
	mutex_unlock(&d->state_lock);
}

static void b8k_buf_free(struct b8k_dma_buffer *buf)
{
	if (buf->cached) {
		dma_unmap_single(vcodec->dev, buf->dma, buf->size, DMA_BIDIRECTIONAL);
		free_pages_exact(buf->cpu, buf->size);
	} else {
		dma_free_coherent(vcodec->dev, buf->size, buf->cpu, buf->dma);
	}
	kfree(buf);
}

static int b8k_release(struct inode *inode, struct file *file)
{
	struct b8k_file *ctx = file->private_data;
	struct b8k_dma_buffer *buf, *tmp;

	b8k_release_owner(vcodec);
	mutex_lock(&ctx->buffers_lock);
	list_for_each_entry_safe(buf, tmp, &ctx->buffers, node) {
		list_del(&buf->node);
		b8k_buf_free(buf);
	}
	mutex_unlock(&ctx->buffers_lock);
	kfree(ctx);
	return 0;
}

static long b8k_alloc_buffer(struct file *file, unsigned long arg, bool cached)
{
	struct b8k_file *ctx = file->private_data;
	struct b8k_dma_buffer *buf;
	struct val_memory mem;

	if (copy_from_user(&mem, (void __user *)arg, sizeof(mem)))
		return -EFAULT;
	if (!mem.u4MemSize || mem.u4MemSize > SZ_32M)
		return -EINVAL;

	buf = kzalloc(sizeof(*buf), GFP_KERNEL);
	if (!buf)
		return -ENOMEM;
	buf->size = PAGE_ALIGN(mem.u4MemSize);
	buf->cached = cached;
	if (cached) {
		/* Zeroed, then handed to the device: the mapping cleans and invalidates the cache lines of the buffer. */
		buf->cpu = alloc_pages_exact(buf->size, GFP_KERNEL | __GFP_ZERO | __GFP_NOWARN | __GFP_RETRY_MAYFAIL);
		if (buf->cpu) {
			buf->dma = dma_map_single(vcodec->dev, buf->cpu, buf->size, DMA_BIDIRECTIONAL);
			if (dma_mapping_error(vcodec->dev, buf->dma)) {
				free_pages_exact(buf->cpu, buf->size);
				kfree(buf);
				return -EIO;
			}
		}
	} else {
		buf->cpu = dma_alloc_coherent(vcodec->dev, buf->size, &buf->dma,
					      GFP_KERNEL | __GFP_RETRY_MAYFAIL | __GFP_NOWARN);
	}
	if (!buf->cpu) {
		kfree(buf);
		return -ENOMEM;
	}
	if (upper_32_bits(buf->dma) ||
	    upper_32_bits((u64)(uintptr_t)buf->cpu)) {
		b8k_buf_free(buf);
		return -ERANGE;
	}

	mem.pvMemPa = lower_32_bits(buf->dma);
	/* Historical ABI abuses this size field to return the kernel VA. */
	mem.u4ReservedSize = (u32)(uintptr_t)buf->cpu;
	mutex_lock(&ctx->buffers_lock);
	list_add_tail(&buf->node, &ctx->buffers);
	mutex_unlock(&ctx->buffers_lock);
	if (copy_to_user((void __user *)arg, &mem, sizeof(mem))) {
		mutex_lock(&ctx->buffers_lock);
		list_del(&buf->node);
		mutex_unlock(&ctx->buffers_lock);
		b8k_buf_free(buf);
		return -EFAULT;
	}
	return 0xff;
}

/* The decoder wrote a frame into a cached buffer behind the CPU's back: drop the stale lines before the CPU reads it. */
static long b8k_sync_cached(struct file *file, unsigned long arg)
{
	struct b8k_file *ctx = file->private_data;
	struct b8k_dma_buffer *buf;
	struct val_memory mem;
	long ret = -ENOENT;

	if (copy_from_user(&mem, (void __user *)arg, sizeof(mem)))
		return -EFAULT;
	mutex_lock(&ctx->buffers_lock);
	list_for_each_entry(buf, &ctx->buffers, node) {
		if (buf->cached && mem.pvMemPa >= buf->dma && mem.pvMemPa < buf->dma + buf->size) {
			dma_sync_single_for_cpu(vcodec->dev, buf->dma, buf->size, DMA_BIDIRECTIONAL);
			ret = 0xff;
			break;
		}
	}
	mutex_unlock(&ctx->buffers_lock);
	return ret;
}

static long b8k_free_buffer(struct file *file, unsigned long arg)
{
	struct b8k_file *ctx = file->private_data;
	struct b8k_dma_buffer *buf, *tmp;
	struct val_memory mem;
	long ret = -ENOENT;

	if (copy_from_user(&mem, (void __user *)arg, sizeof(mem)))
		return -EFAULT;
	mutex_lock(&ctx->buffers_lock);
	list_for_each_entry_safe(buf, tmp, &ctx->buffers, node) {
		if (lower_32_bits(buf->dma) != mem.pvMemPa)
			continue;
		list_del(&buf->node);
		b8k_buf_free(buf);
		mem.pvMemPa = 0;
		mem.u4ReservedSize = 0;
		ret = copy_to_user((void __user *)arg, &mem, sizeof(mem)) ?
			-EFAULT : 0xff;
		break;
	}
	mutex_unlock(&ctx->buffers_lock);
	return ret;
}

static long b8k_lock_hw(unsigned long arg)
{
	struct val_hw_lock lock;
	unsigned long timeout;
	int ret;

	if (copy_from_user(&lock, (void __user *)arg, sizeof(lock)))
		return -EFAULT;
	if (!b8k_vcodec_is_decoder(lock.eDriverType))
		return -EOPNOTSUPP;

	timeout = msecs_to_jiffies(lock.u4TimeoutMs ?: 1000);
	ret = down_trylock(&vcodec->hw_sem);
	if (ret) {
		ret = down_timeout(&vcodec->hw_sem, timeout);
		if (ret)
			return ret == -ETIME ? -ETIMEDOUT : ret;
	}

	ret = b8k_vdec_power_on(vcodec);
	if (ret) {
		up(&vcodec->hw_sem);
		return ret;
	}
	mutex_lock(&vcodec->state_lock);
	vcodec->owned = true;
	vcodec->owner_tgid = task_tgid_nr(current);
	vcodec->owner_handle = lock.pvHandle;
	vcodec->isr_consumed = READ_ONCE(vcodec->isr_sequence);
	if (!vcodec->irq_enabled) {
		enable_irq(vcodec->irq);
		vcodec->irq_enabled = true;
	}
	mutex_unlock(&vcodec->state_lock);
	return 0xff;
}

static long b8k_unlock_hw(unsigned long arg)
{
	struct val_hw_lock lock;

	if (copy_from_user(&lock, (void __user *)arg, sizeof(lock)))
		return -EFAULT;
	if (!b8k_vcodec_is_decoder(lock.eDriverType))
		return -EOPNOTSUPP;
	mutex_lock(&vcodec->state_lock);
	if (!vcodec->owned || vcodec->owner_tgid != task_tgid_nr(current) ||
	    vcodec->owner_handle != lock.pvHandle) {
		mutex_unlock(&vcodec->state_lock);
		return -EPERM;
	}
	if (vcodec->irq_enabled) {
		disable_irq(vcodec->irq);
		vcodec->irq_enabled = false;
	}
	b8k_vdec_power_off(vcodec);
	vcodec->owned = false;
	vcodec->owner_tgid = 0;
	vcodec->owner_handle = 0;
	mutex_unlock(&vcodec->state_lock);
	up(&vcodec->hw_sem);
	wake_up_interruptible(&vcodec->hw_wait);
	return 0xff;
}

static long b8k_wait_isr(unsigned long arg)
{
	struct val_isr isr;
	u32 sequence;
	long ret;

	if (copy_from_user(&isr, (void __user *)arg, sizeof(isr)))
		return -EFAULT;
	if (!b8k_vcodec_is_decoder(isr.eDriverType))
		return -EOPNOTSUPP;
	mutex_lock(&vcodec->state_lock);
	if (!vcodec->owned || vcodec->owner_tgid != task_tgid_nr(current) ||
	    vcodec->owner_handle != isr.pvHandle) {
		mutex_unlock(&vcodec->state_lock);
		return -EPERM;
	}
	sequence = READ_ONCE(vcodec->isr_consumed);
	mutex_unlock(&vcodec->state_lock);

	ret = wait_event_interruptible_timeout(vcodec->isr_wait,
		READ_ONCE(vcodec->isr_sequence) != sequence,
		msecs_to_jiffies(isr.u4TimeoutMs));
	if (ret < 0)
		return ret;
	if (!ret)
		return -2; /* exact vendor timeout result */
	WRITE_ONCE(vcodec->isr_consumed, READ_ONCE(vcodec->isr_sequence));
	return 0xff;
}

static long b8k_counter_ioctl(atomic_t *counter, unsigned long arg, int delta)
{
	u32 value;

	value = delta > 0 ? atomic_inc_return(counter) :
		max(atomic_dec_return(counter), 0);
	if (value == 0 && delta < 0)
		atomic_set(counter, 0);
	return copy_to_user((void __user *)arg, &value, sizeof(value)) ?
		-EFAULT : 0xff;
}

static long b8k_ioctl_inner(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct val_cpu_loading_info info = { };
	struct val_core_loading core;
	s32 cores;

	switch (cmd) {
	case VCODEC_ALLOC_NON_CACHE_BUFFER:
		return b8k_alloc_buffer(file, arg, false);
	case VCODEC_ALLOC_CACHED_BUFFER:
		return b8k_alloc_buffer(file, arg, true);
	case VCODEC_SYNC_CACHED_FOR_CPU:
		return b8k_sync_cached(file, arg);
	case VCODEC_FREE_NON_CACHE_BUFFER:
		return b8k_free_buffer(file, arg);
	case VCODEC_LOCKHW:
		return b8k_lock_hw(arg);
	case VCODEC_UNLOCKHW:
		return b8k_unlock_hw(arg);
	case VCODEC_WAITISR:
		return b8k_wait_isr(arg);
	case VCODEC_INC_DEC_EMI_USER:
		return b8k_counter_ioctl(&vcodec->dec_emi_users, arg, 1);
	case VCODEC_DEC_DEC_EMI_USER:
		return b8k_counter_ioctl(&vcodec->dec_emi_users, arg, -1);
	case VCODEC_INC_ENC_EMI_USER:
		return b8k_counter_ioctl(&vcodec->enc_emi_users, arg, 1);
	case VCODEC_DEC_ENC_EMI_USER:
		return b8k_counter_ioctl(&vcodec->enc_emi_users, arg, -1);
	case VCODEC_GET_CPU_LOADING_INFO:
		return copy_to_user((void __user *)arg, &info, sizeof(info)) ?
			-EFAULT : 0xff;
	case VCODEC_GET_CORE_LOADING:
		if (copy_from_user(&core, (void __user *)arg, sizeof(core)))
			return -EFAULT;
		core.Loading = 0;
		return copy_to_user((void __user *)arg, &core, sizeof(core)) ?
			-EFAULT : 0xff;
	case VCODEC_GET_CORE_NUMBER:
		cores = num_online_cpus();
		return copy_to_user((void __user *)arg, &cores, sizeof(cores)) ?
			-EFAULT : 0xff;
	case VCODEC_SET_THREAD_ID:
	case VCODEC_INITHWLOCK:
	case VCODEC_DEINITHWLOCK:
	case VCODEC_INC_PWR_USER:
	case VCODEC_DEC_PWR_USER:
	case VCODEC_SET_CPU_OPP_LIMIT:
		return 0xff;
	case VCODEC_MB:
		mb();
		return 0xff;
	default:
		return -ENOTTY;
	}
}

static bool b8k_mmap_is_dma(struct b8k_file *ctx, phys_addr_t start,
			    unsigned long size, bool *cached)
{
	struct b8k_dma_buffer *buf;
	bool found = false;

	mutex_lock(&ctx->buffers_lock);
	list_for_each_entry(buf, &ctx->buffers, node) {
		if (start >= buf->dma && start + size <= buf->dma + buf->size) {
			found = true;
			*cached = buf->cached;
			break;
		}
	}
	mutex_unlock(&ctx->buffers_lock);
	return found;
}

static bool trace;
module_param(trace, bool, 0644);
MODULE_PARM_DESC(trace, "log every ioctl (nr, pid, result) and VDEC registers around lock/unlock/wait");

/* Bring-up tracing: the vendor library logs into /dev/alog and /proc/xlog, which this system does not have, so the
 * order of its calls and the registers it leaves behind are the only way to see why a decode stops. */
static long b8k_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	unsigned int nr = _IOC_NR(cmd);
	long ret = b8k_ioctl_inner(file, cmd, arg);

	if (trace && nr != 0x22 && nr != 0x23 && nr != 0x40 && nr != 0x41 && vcodec) {
		dev_info(vcodec->dev, "ioctl nr=0x%02x pid=%d -> %ld owned=%d irq=%u", nr, task_pid_nr(current), ret,
			 READ_ONCE(vcodec->owned), READ_ONCE(vcodec->isr_sequence));
		if ((nr == 0x0d || nr == 0x33 || nr == 0x0b) && READ_ONCE(vcodec->owned))
			dev_info(vcodec->dev, "  vdec regs: +00=%08x +04=%08x +08=%08x +a0=%08x +a4=%08x +a8=%08x",
				 readl(vcodec->vdec + 0x00), readl(vcodec->vdec + 0x04), readl(vcodec->vdec + 0x08),
				 readl(vcodec->vdec + 0xa0), readl(vcodec->vdec + 0xa4), readl(vcodec->vdec + 0xa8));
	}
	return ret;
}

static int b8k_mmap(struct file *file, struct vm_area_struct *vma)
{
	struct b8k_file *ctx = file->private_data;
	phys_addr_t start = (phys_addr_t)vma->vm_pgoff << PAGE_SHIFT;
	unsigned long size = vma->vm_end - vma->vm_start;
	bool registers, cached = false;

	registers = (start >= MT6589_VDEC_GCON_BASE &&
		     start + size <= MT6589_VDEC_GCON_BASE + MT6589_VDEC_GCON_SIZE) ||
		    (start >= MT6589_VDEC_BASE &&
		     start + size <= MT6589_VDEC_BASE + MT6589_VDEC_SIZE);
	if (!registers && !b8k_mmap_is_dma(ctx, start, size, &cached))
		return -EPERM;
	/* Registers: strongly ordered.  Coherent DMA buffers: "normal non-cacheable" (write-combine): the vendor libraries
	 * run ordinary C code on them (unaligned accesses, multi-word moves) and a strongly ordered mapping faults on
	 * those with SIGBUS (alignment exception); the library orders its writes before starting the hardware itself. */
	if (registers)
		vma->vm_page_prot = pgprot_noncached(vma->vm_page_prot);
	else if (!cached)				/* cached buffers keep the ordinary cacheable protection */
		vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
	vm_flags_set(vma, VM_IO | VM_DONTEXPAND | VM_DONTDUMP);
	return remap_pfn_range(vma, vma->vm_start, vma->vm_pgoff, size,
			       vma->vm_page_prot);
}

static const struct file_operations b8k_fops = {
	.owner = THIS_MODULE,
	.open = b8k_open,
	.release = b8k_release,
	.unlocked_ioctl = b8k_ioctl,
	.mmap = b8k_mmap,
	.llseek = noop_llseek,
};

static int b8k_probe(struct platform_device *pdev)
{
	struct b8k_vcodec *d;
	struct device_node *np;
	struct irq_fwspec fwspec = {};
	int ret;

	d = devm_kzalloc(&pdev->dev, sizeof(*d), GFP_KERNEL);
	if (!d)
		return -ENOMEM;
	d->dev = &pdev->dev;
	d->spm = devm_ioremap(&pdev->dev, MT6589_SPM_BASE, MT6589_SPM_SIZE);
	d->smi_ao = devm_ioremap(&pdev->dev, MT6589_SMI_AO_BASE,
				 MT6589_SMI_AO_SIZE);
	d->gcon = devm_ioremap(&pdev->dev, MT6589_VDEC_GCON_BASE,
			       MT6589_VDEC_GCON_SIZE);
	d->vdec = devm_ioremap(&pdev->dev, MT6589_VDEC_BASE, MT6589_VDEC_SIZE);
	if (!d->spm || !d->smi_ao || !d->gcon || !d->vdec)
		return -ENOMEM;
	/* The interrupt is described like the device tree does for the other MT6589 blocks: <GIC_SPI 140 LEVEL_HIGH> on
	 * the mtk-sysirq controller; the module has no DT node of its own (no boot image change). */
	np = of_find_compatible_node(NULL, NULL, "mediatek,mt6589-sysirq");
	if (!np)
		return dev_err_probe(&pdev->dev, -ENODEV, "mtk-sysirq node not found\n");
	fwspec.fwnode = of_fwnode_handle(np);
	fwspec.param_count = 3;
	fwspec.param[0] = 0;				/* GIC_SPI */
	fwspec.param[1] = MT6589_VDEC_SPI;
	fwspec.param[2] = IRQ_TYPE_LEVEL_HIGH;
	d->irq = irq_create_fwspec_mapping(&fwspec);
	of_node_put(np);
	if (d->irq <= 0)
		return dev_err_probe(&pdev->dev, -ENXIO, "cannot map SPI %d\n", MT6589_VDEC_SPI);

	d->clk_vde = b8k_provider_clk("mediatek,mt6589-vdecsys", CLK_VDEC0_VDE);
	if (IS_ERR(d->clk_vde))
		return dev_err_probe(&pdev->dev, PTR_ERR(d->clk_vde), "no vdec0_vde clock\n");
	ret = devm_add_action_or_reset(&pdev->dev, b8k_clk_put, d->clk_vde);
	if (ret)
		return ret;
	d->clk_smi = b8k_provider_clk("mediatek,mt6589-vdecsys", CLK_VDEC1_SMI);
	if (IS_ERR(d->clk_smi))
		return dev_err_probe(&pdev->dev, PTR_ERR(d->clk_smi), "no vdec1_smi clock\n");
	ret = devm_add_action_or_reset(&pdev->dev, b8k_clk_put, d->clk_smi);
	if (ret)
		return ret;

	sema_init(&d->hw_sem, 1);
	mutex_init(&d->state_lock);
	init_waitqueue_head(&d->hw_wait);
	init_waitqueue_head(&d->isr_wait);
	atomic_set(&d->dec_emi_users, 0);
	atomic_set(&d->enc_emi_users, 0);
	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
	if (ret)
		return ret;

	/* IRQF_NO_AUTOEN: the line stays masked from the start (depth 1); LOCKHW enables it after the clocks are on, the
	 * handler reads VDEC registers and must never run with the block gated. */
	ret = request_irq(d->irq, b8k_vdec_irq, IRQF_NO_AUTOEN, VCODEC_NAME, d);
	if (ret)
		return ret;

	d->devt = MKDEV(VCODEC_MAJOR, 0);
	ret = register_chrdev_region(d->devt, 1, VCODEC_NAME);
	if (ret)
		goto err_irq;
	cdev_init(&d->cdev, &b8k_fops);
	d->cdev.owner = THIS_MODULE;
	ret = cdev_add(&d->cdev, d->devt, 1);
	if (ret)
		goto err_chrdev;
	d->class = class_create(VCODEC_NAME);
	if (IS_ERR(d->class)) {
		ret = PTR_ERR(d->class);
		goto err_cdev;
	}
	d->char_dev = device_create(d->class, &pdev->dev, d->devt, NULL,
				    VCODEC_NAME);
	if (IS_ERR(d->char_dev)) {
		ret = PTR_ERR(d->char_dev);
		goto err_class;
	}

	platform_set_drvdata(pdev, d);
	vcodec = d;
	dev_info(&pdev->dev, "/dev/%s ready, decoder ABI only, IRQ %d\n",
		 VCODEC_NAME, d->irq);
	return 0;

err_class:
	class_destroy(d->class);
err_cdev:
	cdev_del(&d->cdev);
err_chrdev:
	unregister_chrdev_region(d->devt, 1);
err_irq:
	free_irq(d->irq, d);
	return ret;
}

static void b8k_remove(struct platform_device *pdev)
{
	struct b8k_vcodec *d = platform_get_drvdata(pdev);

	device_destroy(d->class, d->devt);
	class_destroy(d->class);
	cdev_del(&d->cdev);
	unregister_chrdev_region(d->devt, 1);
	free_irq(d->irq, d);
	vcodec = NULL;
}

static struct platform_driver b8k_driver = {
	.probe = b8k_probe,
	.remove = b8k_remove,
	.driver = {
		.name = "b8k-vcodec",
	},
};

static int __init b8k_init(void)
{
	struct platform_device_info info = {
		.name = "b8k-vcodec",
		.id = PLATFORM_DEVID_NONE,
		.res = vcodec_resources,
		.num_res = ARRAY_SIZE(vcodec_resources),
	};
	int ret;

	ret = platform_driver_register(&b8k_driver);
	if (ret)
		return ret;
	vcodec_pdev = platform_device_register_full(&info);
	if (IS_ERR(vcodec_pdev)) {
		ret = PTR_ERR(vcodec_pdev);
		platform_driver_unregister(&b8k_driver);
		return ret;
	}
	return 0;
}

static void __exit b8k_exit(void)
{
	platform_device_unregister(vcodec_pdev);
	platform_driver_unregister(&b8k_driver);
}

module_init(b8k_init);
module_exit(b8k_exit);

MODULE_AUTHOR("kz-creator");
MODULE_DESCRIPTION("MT6589/MT8125 legacy /dev/Vcodec decoder ABI");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:b8k-vcodec");
