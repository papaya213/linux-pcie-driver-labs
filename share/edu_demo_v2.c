// SPDX-License-Identifier: GPL-2.0
/* QEMU EDU PCI demo: MMIO, MSI, factorial, DMA loopback, timeout injection. */
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/io.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/completion.h>
#include <linux/mutex.h>
#include <linux/slab.h>
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/string.h>

#define EDU_VENDOR_ID        0x1234
#define EDU_DEVICE_ID        0x11e8

#define EDU_REG_ID           0x00
#define EDU_REG_INVERT       0x04
#define EDU_REG_FACT         0x08
#define EDU_REG_STATUS       0x20
#define EDU_REG_IRQ_STATUS   0x24
#define EDU_REG_IRQ_ACK      0x64
#define EDU_REG_DMA_SRC      0x80
#define EDU_REG_DMA_DST      0x88
#define EDU_REG_DMA_COUNT    0x90
#define EDU_REG_DMA_CMD      0x98

#define EDU_STATUS_BUSY      0x01
#define EDU_STATUS_FACT_IRQ  0x80
#define EDU_IRQ_FACT        0x001
#define EDU_IRQ_DMA         0x100
#define EDU_DMA_START       0x01
#define EDU_DMA_TO_RAM      0x02
#define EDU_DMA_IRQ_EN      0x04
#define EDU_BUFFER_ADDR     0x40000ULL

#define EDU_TEST_LEN        128
#define EDU_ALLOC_LEN       (2 * EDU_TEST_LEN)
#define EDU_IRQ_WAIT_MS     2000
#define EDU_NOIRQ_WAIT_MS    350
#define EDU_IDLE_WAIT_MS    2500

struct edu_dev {
    struct pci_dev *pdev;
    void __iomem *bar0;
    void *dma_cpu;
    dma_addr_t dma_handle;
    struct completion dma_done;
    struct mutex test_mutex;
    atomic_t dma_irqs;
    bool stuck;
    char last_result[128];
};

static bool edu_wait_idle(struct edu_dev *ed, unsigned int timeout_ms)
{
    unsigned long deadline = jiffies + msecs_to_jiffies(timeout_ms);

    while (readq(ed->bar0 + EDU_REG_DMA_CMD) & EDU_DMA_START) {
        if (time_after_eq(jiffies, deadline))
            return false;
        msleep(20);
    }
    return true;
}

static irqreturn_t edu_irq_handler(int irq, void *arg)
{
    struct edu_dev *ed = arg;
    u32 cause = readl(ed->bar0 + EDU_REG_IRQ_STATUS);

    if (!cause)
        return IRQ_NONE;

    /* Acknowledge before waking the waiting context. */
    writel(cause, ed->bar0 + EDU_REG_IRQ_ACK);
    readl(ed->bar0 + EDU_REG_IRQ_STATUS); /* Flush MMIO write */

    if (cause & EDU_IRQ_DMA) {
        atomic_inc(&ed->dma_irqs);
        complete(&ed->dma_done);
    }
    if (cause & EDU_IRQ_FACT)
        dev_info(&ed->pdev->dev, "factorial done: result=%u\n",
                 readl(ed->bar0 + EDU_REG_FACT));

    return IRQ_HANDLED;
}

static ssize_t factorial_result_show(struct device *dev,
                                     struct device_attribute *attr, char *buf)
{
    struct edu_dev *ed = pci_get_drvdata(to_pci_dev(dev));

    if (readl(ed->bar0 + EDU_REG_STATUS) & EDU_STATUS_BUSY)
        return sysfs_emit(buf, "busy\n");
    return sysfs_emit(buf, "%u\n", readl(ed->bar0 + EDU_REG_FACT));
}
static DEVICE_ATTR_RO(factorial_result);

/* Caller holds test_mutex; no concurrent DMA commands may be in flight. */
static int edu_dma_transfer(struct edu_dev *ed, bool to_ram, bool irq_enabled)
{
    u64 src = to_ram ? EDU_BUFFER_ADDR : (u64)ed->dma_handle;
    u64 dst = to_ram ? (u64)ed->dma_handle + EDU_TEST_LEN : EDU_BUFFER_ADDR;
    u32 command = EDU_DMA_START | (to_ram ? EDU_DMA_TO_RAM : 0) |
                  (irq_enabled ? EDU_DMA_IRQ_EN : 0);
    unsigned long waited;

    if (readq(ed->bar0 + EDU_REG_DMA_CMD) & EDU_DMA_START)
        return -EBUSY;

    /* Clear stale completion status before reusing the same MSI vector. */
    writel(EDU_IRQ_DMA, ed->bar0 + EDU_REG_IRQ_ACK);
    readl(ed->bar0 + EDU_REG_IRQ_STATUS);
    reinit_completion(&ed->dma_done);

    writeq(src, ed->bar0 + EDU_REG_DMA_SRC);
    writeq(dst, ed->bar0 + EDU_REG_DMA_DST);
    writeq(EDU_TEST_LEN, ed->bar0 + EDU_REG_DMA_COUNT);
    writel(command, ed->bar0 + EDU_REG_DMA_CMD);

    waited = wait_for_completion_timeout(&ed->dma_done,
                    msecs_to_jiffies(irq_enabled ? EDU_IRQ_WAIT_MS :
                                    EDU_NOIRQ_WAIT_MS));

    if (!waited) {
        /* A missing IRQ is recoverable ONLY after the DMA engine is idle. */
        if (!edu_wait_idle(ed, EDU_IDLE_WAIT_MS)) {
            ed->stuck = true;
            dev_err(&ed->pdev->dev,
                    "DMA engine still busy; further DMA tests disabled\n");
            return -EBUSY;
        }
        writel(EDU_IRQ_DMA, ed->bar0 + EDU_REG_IRQ_ACK);
        readl(ed->bar0 + EDU_REG_IRQ_STATUS);
        dev_warn(&ed->pdev->dev,
                 "DMA completion IRQ absent; engine idle, next test may retry\n");
        return -ETIMEDOUT;
    }

    /* EDU clears START before emitting its completion interrupt. */
    if (readq(ed->bar0 + EDU_REG_DMA_CMD) & EDU_DMA_START)
        return -EIO;
    return 0;
}

static int edu_dma_loopback(struct edu_dev *ed, bool irq_enabled)
{
    u8 *ptr = ed->dma_cpu;
    int i, ret;

    memset(ptr, 0, EDU_ALLOC_LEN);
    for (i = 0; i < EDU_TEST_LEN; i++)
        ptr[i] = (u8)(i * 7 + 3);

    /* Transfer 1: guest RAM -> device's 4 KiB internal memory. */
    ret = edu_dma_transfer(ed, false, irq_enabled);
    if (ret)
        return ret;

    /* Transfer 2: device's internal memory -> second half of guest RAM. */
    ret = edu_dma_transfer(ed, true, true);
    if (ret)
        return ret;

    if (memcmp(ptr, ptr + EDU_TEST_LEN, EDU_TEST_LEN)) {
        dev_err(&ed->pdev->dev, "DMA loopback data mismatch\n");
        return -EIO;
    }
    dev_info(&ed->pdev->dev, "DMA loopback PASS (%d bytes round-trip)\n",
             EDU_TEST_LEN);
    return 0;
}

static ssize_t dma_test_show(struct device *dev,
                             struct device_attribute *attr, char *buf)
{
    struct edu_dev *ed = pci_get_drvdata(to_pci_dev(dev));
    ssize_t ret;

    mutex_lock(&ed->test_mutex);
    ret = sysfs_emit(buf, "%s (dma_irq_count=%d)\n",
                     ed->last_result, atomic_read(&ed->dma_irqs));
    mutex_unlock(&ed->test_mutex);
    return ret;
}

static ssize_t dma_test_store(struct device *dev,
                              struct device_attribute *attr,
                              const char *buf, size_t count)
{
    struct edu_dev *ed = pci_get_drvdata(to_pci_dev(dev));
    bool irq_enabled;
    int ret;

    if (sysfs_streq(buf, "run"))
        irq_enabled = true;
    else if (sysfs_streq(buf, "noirq"))
        irq_enabled = false;
    else
        return -EINVAL;

    mutex_lock(&ed->test_mutex);
    if (ed->stuck) {
        ret = -EIO;
        strscpy(ed->last_result, "FAULT: DMA stuck; device reset needed",
                sizeof(ed->last_result));
        goto out;
    }

    ret = edu_dma_loopback(ed, irq_enabled);
    if (!ret)
        scnprintf(ed->last_result, sizeof(ed->last_result),
                  "PASS: %u bytes RAM -> EDU -> RAM match", EDU_TEST_LEN);
    else if (ret == -ETIMEDOUT)
        strscpy(ed->last_result,
                "RECOVERED: missing DMA IRQ; engine idle; retry permitted",
                sizeof(ed->last_result));
    else if (ret == -EBUSY)
        strscpy(ed->last_result,
                "FAULT: DMA engine busy; do not submit again",
                sizeof(ed->last_result));
    else
        scnprintf(ed->last_result, sizeof(ed->last_result),
                  "FAIL: DMA test error=%d", ret);
out:
    mutex_unlock(&ed->test_mutex);
    /* On expected noirq injection, echo reports ETIMEDOUT; read shows state. */
    return ret ? ret : count;
}
static DEVICE_ATTR_RW(dma_test);

static int edu_probe(struct pci_dev *pdev,
                     const struct pci_device_id *id)
{
    struct edu_dev *ed;
    u32 input = 0x12345678;
    int ret, irq;

    ed = kzalloc(sizeof(*ed), GFP_KERNEL);
    if (!ed)
        return -ENOMEM;
    ed->pdev = pdev;
    init_completion(&ed->dma_done);
    mutex_init(&ed->test_mutex);
    atomic_set(&ed->dma_irqs, 0);
    strscpy(ed->last_result, "not run", sizeof(ed->last_result));

    ret = pci_enable_device(pdev);
    if (ret)
        goto err_free_dev;

    ret = pci_request_region(pdev, 0, "edu_demo");
    if (ret)
        goto err_disable;

    if (!(pci_resource_flags(pdev, 0) & IORESOURCE_MEM) ||
        pci_resource_len(pdev, 0) < EDU_BUFFER_ADDR + 4096) {
        ret = -ENODEV;
        goto err_release;
    }

    ed->bar0 = pci_iomap(pdev, 0, 0);
    if (!ed->bar0) {
        ret = -ENOMEM;
        goto err_release;
    }
    pci_set_drvdata(pdev, ed);

    dev_info(&pdev->dev, "EDU version=0x%08x\n",
             readl(ed->bar0 + EDU_REG_ID));
    writel(input, ed->bar0 + EDU_REG_INVERT);
    if (readl(ed->bar0 + EDU_REG_INVERT) != ~input) {
        ret = -EIO;
        goto err_unmap;
    }

    /* EDU default address mask is 28-bit.  Never substitute CPU virtual addr. */
    ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(28));
    if (ret) {
        dev_err(&pdev->dev, "28-bit DMA mask unsupported\n");
        goto err_unmap;
    }

    pci_set_master(pdev); /* Required for DMA and EDU MSI delivery. */

    ed->dma_cpu = dma_alloc_coherent(&pdev->dev, EDU_ALLOC_LEN,
                                     &ed->dma_handle, GFP_KERNEL);
    if (!ed->dma_cpu) {
        ret = -ENOMEM;
        goto err_clear_master;
    }

    ret = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSI);
    if (ret < 0)
        goto err_dma_free;
    irq = pci_irq_vector(pdev, 0);
    if (irq < 0) {
        ret = irq;
        goto err_vectors;
    }

    writel(EDU_IRQ_FACT | EDU_IRQ_DMA, ed->bar0 + EDU_REG_IRQ_ACK);
    readl(ed->bar0 + EDU_REG_IRQ_STATUS);
    ret = request_irq(irq, edu_irq_handler, 0, "edu_demo", ed);
    if (ret)
        goto err_vectors;

    ret = device_create_file(&pdev->dev, &dev_attr_factorial_result);
    if (ret)
        goto err_irq;
    ret = device_create_file(&pdev->dev, &dev_attr_dma_test);
    if (ret)
        goto err_fact_file;

    /* Keep the previously working factorial/MSI exercise. */
    writel(EDU_STATUS_FACT_IRQ, ed->bar0 + EDU_REG_STATUS);
    writel(5, ed->bar0 + EDU_REG_FACT);
    dev_info(&pdev->dev,
             "EDU ready: irq=%d, DMA address=%pad, sysfs dma_test available\n",
             irq, &ed->dma_handle);
    return 0;

err_fact_file:
    device_remove_file(&pdev->dev, &dev_attr_factorial_result);
err_irq:
    free_irq(irq, ed);
err_vectors:
    pci_free_irq_vectors(pdev);
err_dma_free:
    dma_free_coherent(&pdev->dev, EDU_ALLOC_LEN,
                      ed->dma_cpu, ed->dma_handle);
err_clear_master:
    pci_clear_master(pdev);
err_unmap:
    pci_set_drvdata(pdev, NULL);
    pci_iounmap(pdev, ed->bar0);
err_release:
    pci_release_region(pdev, 0);
err_disable:
    pci_disable_device(pdev);
err_free_dev:
    kfree(ed);
    return ret;
}

static void edu_remove(struct pci_dev *pdev)
{
    struct edu_dev *ed = pci_get_drvdata(pdev);
    bool dma_idle;

    /* Prevent new sysfs transactions and wait for active callbacks to finish. */
    device_remove_file(&pdev->dev, &dev_attr_dma_test);
    device_remove_file(&pdev->dev, &dev_attr_factorial_result);

    mutex_lock(&ed->test_mutex);
    dma_idle = edu_wait_idle(ed, EDU_IDLE_WAIT_MS);
    if (!dma_idle)
        dev_err(&pdev->dev,
                "DMA still active: coherent buffer will remain pinned\n");
    writel(0, ed->bar0 + EDU_REG_STATUS); /* Disable factorial IRQ */
    writel(EDU_IRQ_FACT | EDU_IRQ_DMA, ed->bar0 + EDU_REG_IRQ_ACK);
    readl(ed->bar0 + EDU_REG_IRQ_STATUS);
    mutex_unlock(&ed->test_mutex);

    free_irq(pci_irq_vector(pdev, 0), ed);
    pci_free_irq_vectors(pdev);
    pci_clear_master(pdev);

    /* A real driver would quiesce/reset hardware first.  If EDU remains
     * busy, deliberately retain the DMA mapping rather than risk a DMA
     * write into memory returned to the allocator.  VM reset clears it.
     */
    if (dma_idle)
        dma_free_coherent(&pdev->dev, EDU_ALLOC_LEN,
                          ed->dma_cpu, ed->dma_handle);
    pci_set_drvdata(pdev, NULL);
    pci_iounmap(pdev, ed->bar0);
    pci_release_region(pdev, 0);
    pci_disable_device(pdev);
    kfree(ed);
    dev_info(&pdev->dev, "EDU driver removed\n");
}

static const struct pci_device_id edu_ids[] = {
    { PCI_DEVICE(EDU_VENDOR_ID, EDU_DEVICE_ID) },
    { 0 }
};
MODULE_DEVICE_TABLE(pci, edu_ids);

static struct pci_driver edu_driver = {
    .name = "edu_demo",
    .id_table = edu_ids,
    .probe = edu_probe,
    .remove = edu_remove,
};
module_pci_driver(edu_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("QEMU EDU PCI: MMIO, MSI, factorial, DMA loopback & recovery lab");
