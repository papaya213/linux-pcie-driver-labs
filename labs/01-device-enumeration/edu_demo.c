
#include <linux/module.h>
#include <linux/pci.h>
#include <linux/io.h>
#include <linux/interrupt.h>
#include <linux/device.h>

#define EDU_VENDOR_ID 0x1234
#define EDU_DEVICE_ID 0x11e8

#define EDU_REG_ID          0x00
#define EDU_REG_INVERT      0x04
#define EDU_REG_IRQ_STATUS  0x24
#define EDU_REG_IRQ_RAISE   0x60
#define EDU_REG_IRQ_ACK     0x64

#define EDU_TEST_IRQ        0x01

#define EDU_REG_FACT          0x08
#define EDU_REG_STATUS        0x20

#define EDU_STATUS_COMPUTING  0x01
#define EDU_STATUS_IRQFACT    0x80

#define EDU_IRQ_FACT          0x01

static irqreturn_t edu_irq_handler(int irq, void *dev_id)
{
    struct pci_dev *pdev = dev_id;
    void __iomem *bar0 = pci_get_drvdata(pdev);
    u32 status, result, remaining;

    status = readl(bar0 + EDU_REG_IRQ_STATUS);

    if (!status)
        return IRQ_NONE;

    dev_info(&pdev->dev,
             "MSI received: irq=%d, status=0x%08x\n",
             irq, status);

    /* Factorial computation completed */
    if (status & EDU_IRQ_FACT) {
        result = readl(bar0 + EDU_REG_FACT);

        dev_info(&pdev->dev,
                 "Factorial result = %u\n", result);

        if (result != 120)
            dev_err(&pdev->dev,
                    "Factorial verification failed\n");
    }

    /* Acknowledge interrupt */
    writel(status, bar0 + EDU_REG_IRQ_ACK);

    remaining = readl(bar0 + EDU_REG_IRQ_STATUS);

    dev_info(&pdev->dev,
             "IRQ status after ACK: 0x%08x\n",
             remaining);

    return IRQ_HANDLED;
}

static ssize_t factorial_result_show(
    struct device *dev,
    struct device_attribute *attr,
    char *buf)
{
    struct pci_dev *pdev = to_pci_dev(dev);
    void __iomem *bar0 = pci_get_drvdata(pdev);
    u32 status, result;

    status = readl(bar0 + EDU_REG_STATUS);

    if (status & EDU_STATUS_COMPUTING)
        return sysfs_emit(buf, "busy\n");

    result = readl(bar0 + EDU_REG_FACT);

    return sysfs_emit(buf, "%u\n", result);
}

static DEVICE_ATTR_RO(factorial_result);

static int edu_probe(struct pci_dev *pdev,
                     const struct pci_device_id *id)
{
    void __iomem *bar0;
    u32 version, input = 0x12345678, output;
    u32 status;
    int ret, irq;

    dev_info(&pdev->dev, "EDU probe started\n");

    ret = pci_enable_device(pdev);
    if (ret)
        return ret;
    
    /* Allow the device to initiate memory transactions */
    pci_set_master(pdev);

    ret = pci_request_region(pdev, 0, "edu_demo");
    if (ret)
        goto err_disable;

    if (!(pci_resource_flags(pdev, 0) & IORESOURCE_MEM) ||
        pci_resource_len(pdev, 0) < EDU_REG_IRQ_ACK + 4) {
        ret = -ENODEV;
        goto err_release;
    }

    bar0 = pci_iomap(pdev, 0, 0);
    if (!bar0) {
        ret = -ENOMEM;
        goto err_release;
    }

    pci_set_drvdata(pdev, bar0);

    /* MMIO verification */
    version = readl(bar0 + EDU_REG_ID);

    writel(input, bar0 + EDU_REG_INVERT);
    output = readl(bar0 + EDU_REG_INVERT);

    dev_info(&pdev->dev, "version: 0x%08x\n", version);
    dev_info(&pdev->dev,
             "MMIO: wrote 0x%08x, read 0x%08x\n",
             input, output);

    if (output != ~input) {
        ret = -EIO;
        goto err_unmap;
    }

    dev_info(&pdev->dev, "MMIO verification passed\n");

    /* Clear any stale pending interrupt */
    status = readl(bar0 + EDU_REG_IRQ_STATUS);
    if (status)
        writel(status, bar0 + EDU_REG_IRQ_ACK);

    /* Allocate one MSI vector, no INTx fallback */
    ret = pci_alloc_irq_vectors(pdev, 1, 1, PCI_IRQ_MSI);
    if (ret < 0) {
        dev_err(&pdev->dev,
                "Failed to allocate MSI vector: %d\n", ret);
        goto err_unmap;
    }

    irq = pci_irq_vector(pdev, 0);
    if (irq < 0) {
        ret = irq;
        goto err_free_vectors;
    }

    /* Register interrupt handler */
    ret = request_irq(irq, edu_irq_handler, 0,
                      "edu_demo", pdev);
    if (ret)
        goto err_free_vectors;

    

    dev_info(&pdev->dev, "MSI enabled, Linux IRQ=%d\n", irq);

    ret = device_create_file(
                   &pdev->dev, &dev_attr_factorial_result);

    if (ret)
        goto err_free_irq;

    /* Enable factorial completion interrupt */
    writel(EDU_STATUS_IRQFACT, bar0 + EDU_REG_STATUS);

    /* Start asynchronous factorial computation */
    dev_info(&pdev->dev, "Starting factorial(5)\n");

    writel(5, bar0 + EDU_REG_FACT);

    return 0;


err_free_irq:
    free_irq(irq, pdev);
err_free_vectors:
    pci_free_irq_vectors(pdev);
err_unmap:
    pci_set_drvdata(pdev, NULL);
    pci_iounmap(pdev, bar0);
err_release:
    pci_release_region(pdev, 0);
err_disable:
    pci_clear_master(pdev);
    pci_disable_device(pdev);
    return ret;
}

static void edu_remove(struct pci_dev *pdev)
{
    void __iomem *bar0 = pci_get_drvdata(pdev);
    u32 status;

    /* No asynchronous device work in this demo.
     * Clear any outstanding interrupt cause.
     */
    status = readl(bar0 + EDU_REG_IRQ_STATUS);
    if (status)
        writel(status, bar0 + EDU_REG_IRQ_ACK);

    /* Disable factorial completion interrupt */
    writel(0, bar0 + EDU_REG_STATUS);

    /* Flush MMIO write */
    readl(bar0 + EDU_REG_STATUS);    

    free_irq(pci_irq_vector(pdev, 0), pdev);
    pci_free_irq_vectors(pdev);

    pci_clear_master(pdev);

    pci_set_drvdata(pdev, NULL);
    device_remove_file(&pdev->dev,
                   &dev_attr_factorial_result);
    pci_iounmap(pdev, bar0);
    pci_release_region(pdev, 0);
    pci_disable_device(pdev);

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
MODULE_DESCRIPTION("QEMU EDU PCI driver with MSI test");

