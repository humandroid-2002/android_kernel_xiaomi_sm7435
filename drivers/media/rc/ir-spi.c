// SPDX-License-Identifier: GPL-2.0
// SPI driven IR LED device driver
//
// Copyright (c) 2016 Samsung Electronics Co., Ltd.
// Copyright (c) Andi Shyti <andi@etezian.org>

#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/limits.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of_gpio.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/spi/spi.h>
#include <linux/uaccess.h>
#include <media/rc-core.h>
#include <uapi/linux/lirc.h>

#define IR_SPI_DRIVER_NAME		"ir-spi"

#define IR_SPI_DEFAULT_FREQUENCY	38000
#define IR_SPI_MAX_BUFSIZE		32768

#define IR_SPI_QCOM_DEFAULT_FREQUENCY	1920000
#define IR_SPI_QCOM_BIT_PER_WORD	32
#define IR_SPI_QCOM_DATA_BUFFER		150000

struct ir_spi_data {
	u32 freq;
	bool negated;

	u16 tx_buf[IR_SPI_MAX_BUFSIZE];
	u16 pulse;
	u16 space;

	struct rc_dev *rc;
	struct spi_device *spi;
	struct regulator *regulator;

	struct mutex mutex;
	u16 nusers;
	unsigned int qcom_tx_len;
	size_t buffer_size;
	u8 *buffer;
	struct miscdevice misc;
	bool misc_registered;
};

static int ir_spi_tx(struct rc_dev *dev,
		     unsigned int *buffer, unsigned int count)
{
	int i;
	int ret;
	unsigned int len = 0;
	struct ir_spi_data *idata = dev->priv;
	struct spi_transfer xfer;

	/* convert the pulse/space signal to raw binary signal */
	for (i = 0; i < count; i++) {
		unsigned int periods;
		int j;
		u16 val;

		periods = DIV_ROUND_CLOSEST(buffer[i] * idata->freq, 1000000);

		if (len + periods >= IR_SPI_MAX_BUFSIZE)
			return -EINVAL;

		/*
		 * the first value in buffer is a pulse, so that 0, 2, 4, ...
		 * contain a pulse duration. On the contrary, 1, 3, 5, ...
		 * contain a space duration.
		 */
		val = (i % 2) ? idata->space : idata->pulse;
		for (j = 0; j < periods; j++)
			idata->tx_buf[len++] = val;
	}

	memset(&xfer, 0, sizeof(xfer));

	xfer.speed_hz = idata->freq * 16;
	xfer.len = len * sizeof(*idata->tx_buf);
	xfer.tx_buf = idata->tx_buf;

	if (idata->regulator) {
		ret = regulator_enable(idata->regulator);
		if (ret)
			return ret;
	}

	ret = spi_sync_transfer(idata->spi, &xfer, 1);
	if (ret)
		dev_err(&idata->spi->dev, "unable to deliver the signal\n");

	if (idata->regulator)
		regulator_disable(idata->regulator);

	return ret ? ret : count;
}

static int ir_spi_set_tx_carrier(struct rc_dev *dev, u32 carrier)
{
	struct ir_spi_data *idata = dev->priv;

	if (!carrier)
		return -EINVAL;

	idata->freq = carrier;

	return 0;
}

static int ir_spi_set_duty_cycle(struct rc_dev *dev, u32 duty_cycle)
{
	struct ir_spi_data *idata = dev->priv;
	int bits = (duty_cycle * 15) / 100;

	idata->pulse = GENMASK(bits, 0);

	if (idata->negated) {
		idata->pulse = ~idata->pulse;
		idata->space = 0xffff;
	} else {
		idata->space = 0;
	}

	return 0;
}

static int ir_spi_chardev_open(struct inode *inode, struct file *file)
{
	struct miscdevice *misc = file->private_data;
	struct ir_spi_data *idata = container_of(misc, struct ir_spi_data, misc);
	int ret = 0;

	mutex_lock(&idata->mutex);
	if (idata->nusers >= SHRT_MAX) {
		ret = -EBUSY;
	} else {
		idata->nusers++;
		file->private_data = idata;
	}
	mutex_unlock(&idata->mutex);

	if (ret)
		dev_err(&idata->spi->dev, "device busy\n");

	return ret;
}

static int ir_spi_chardev_release(struct inode *inode, struct file *file)
{
	struct ir_spi_data *idata = file->private_data;

	mutex_lock(&idata->mutex);
	if (idata->nusers)
		idata->nusers--;
	if (!idata->nusers)
		idata->qcom_tx_len = 0;
	mutex_unlock(&idata->mutex);

	return 0;
}

static long ir_spi_chardev_ioctl(struct file *file, unsigned int cmd,
				 unsigned long arg)
{
	struct ir_spi_data *idata = file->private_data;
	u32 len;
	int ret;

	if (cmd != LIRC_SET_SEND_MODE)
		return -EINVAL;

	if (get_user(len, (u32 __user *)arg))
		return -EFAULT;

	mutex_lock(&idata->mutex);
	if (idata->qcom_tx_len == len) {
		ret = 0;
		goto out_unlock;
	}
	if (idata->nusers > 1) {
		ret = -EPERM;
		goto out_unlock;
	}

	if (len > idata->buffer_size) {
		u8 *new_buf;

		new_buf = devm_kmalloc(&idata->spi->dev, len,
				       GFP_KERNEL | GFP_DMA);
		if (!new_buf) {
			ret = -ENOMEM;
			goto out_unlock;
		}
		devm_kfree(&idata->spi->dev, idata->buffer);
		idata->buffer = new_buf;
		idata->buffer_size = len;
	}

	idata->qcom_tx_len = len;
	ret = 0;

out_unlock:
	mutex_unlock(&idata->mutex);

	return ret;
}

static ssize_t ir_spi_chardev_write(struct file *file,
				    const char __user *buffer,
				    size_t length, loff_t *offset)
{
	struct ir_spi_data *idata = file->private_data;
	struct spi_transfer xfer;
	bool preset;
	int ret = 0;

	if (!length || length > UINT_MAX)
		return -EINVAL;

	mutex_lock(&idata->mutex);
	if (idata->qcom_tx_len && idata->qcom_tx_len != length) {
		ret = -EINVAL;
		goto out_unlock;
	}
	preset = idata->qcom_tx_len != 0;

	if (length > idata->buffer_size) {
		u8 *new_buf;

		new_buf = devm_kmalloc(&idata->spi->dev, length,
				       GFP_KERNEL | GFP_DMA);
		if (!new_buf) {
			ret = -ENOMEM;
			goto out_unlock;
		}
		devm_kfree(&idata->spi->dev, idata->buffer);
		idata->buffer = new_buf;
		idata->buffer_size = length;
	}

	if (!preset)
		idata->qcom_tx_len = length;

	if (copy_from_user(idata->buffer, buffer, length)) {
		ret = -EFAULT;
		goto out_reset;
	}

	memset(&xfer, 0, sizeof(xfer));
	xfer.speed_hz = IR_SPI_QCOM_DEFAULT_FREQUENCY;
	xfer.bits_per_word = IR_SPI_QCOM_BIT_PER_WORD;
	xfer.len = length;
	xfer.tx_buf = idata->buffer;

	ret = spi_sync_transfer(idata->spi, &xfer, 1);
	if (ret)
		dev_err(&idata->spi->dev, "unable to deliver the signal\n");

out_reset:
	if (!preset)
		idata->qcom_tx_len = 0;

out_unlock:
	mutex_unlock(&idata->mutex);

	return ret ? ret : length;
}

static const struct file_operations ir_spi_fops = {
	.owner          = THIS_MODULE,
	.open           = ir_spi_chardev_open,
	.release        = ir_spi_chardev_release,
	.write          = ir_spi_chardev_write,
	.llseek         = noop_llseek,
	.unlocked_ioctl = ir_spi_chardev_ioctl,
	.compat_ioctl   = ir_spi_chardev_ioctl,
};

static int ir_spi_probe(struct spi_device *spi)
{
	int ret;
	u8 dc;
	struct ir_spi_data *idata;

	idata = devm_kzalloc(&spi->dev, sizeof(*idata), GFP_KERNEL);
	if (!idata)
		return -ENOMEM;

	mutex_init(&idata->mutex);
	spi_set_drvdata(spi, idata);

	idata->regulator = devm_regulator_get_optional(&spi->dev,
						       "irda_regulator");
	if (IS_ERR(idata->regulator)) {
		if (PTR_ERR(idata->regulator) != -ENODEV)
			return PTR_ERR(idata->regulator);
		idata->regulator = NULL;
	}

	idata->rc = devm_rc_allocate_device(&spi->dev, RC_DRIVER_IR_RAW_TX);
	if (!idata->rc)
		return -ENOMEM;

	idata->rc->tx_ir           = ir_spi_tx;
	idata->rc->s_tx_carrier    = ir_spi_set_tx_carrier;
	idata->rc->s_tx_duty_cycle = ir_spi_set_duty_cycle;
	idata->rc->device_name	   = "IR SPI";
	idata->rc->driver_name     = IR_SPI_DRIVER_NAME;
	idata->rc->priv            = idata;
	idata->spi                 = spi;

	idata->buffer = devm_kmalloc(&spi->dev, IR_SPI_QCOM_DATA_BUFFER,
				     GFP_KERNEL | GFP_DMA);
	if (!idata->buffer)
		return -ENOMEM;
	idata->buffer_size = IR_SPI_QCOM_DATA_BUFFER;

	idata->negated = of_property_read_bool(spi->dev.of_node,
							"led-active-low");
	ret = of_property_read_u8(spi->dev.of_node, "duty-cycle", &dc);
	if (ret)
		dc = 50;

	/* ir_spi_set_duty_cycle cannot fail,
	 * it returns int to be compatible with the
	 * rc->s_tx_duty_cycle function
	 */
	ir_spi_set_duty_cycle(idata->rc, dc);

	idata->freq = IR_SPI_DEFAULT_FREQUENCY;

	ret = devm_rc_register_device(&spi->dev, idata->rc);
	if (ret)
		return ret;

	idata->misc.minor = MISC_DYNAMIC_MINOR;
	idata->misc.name = "ir_spi";
	idata->misc.fops = &ir_spi_fops;
	idata->misc.nodename = "ir_spi";
	idata->misc.mode = 0666;

	ret = misc_register(&idata->misc);
	if (ret) {
		dev_err(&spi->dev, "failed to register ir_spi misc device: %d\n",
			ret);
		return ret;
	}
	idata->misc_registered = true;

	return 0;
}

static void ir_spi_remove(struct spi_device *spi)
{
	struct ir_spi_data *idata = spi_get_drvdata(spi);

	if (idata->misc_registered)
		misc_deregister(&idata->misc);
}

static const struct of_device_id ir_spi_of_match[] = {
	{ .compatible = "ir-spi-led" },
	{ .compatible = "ir-spi" },
	{},
};
MODULE_DEVICE_TABLE(of, ir_spi_of_match);

static const struct spi_device_id ir_spi_ids[] = {
	{ "ir-spi-led" },
	{ "ir-spi" },
	{},
};
MODULE_DEVICE_TABLE(spi, ir_spi_ids);

static struct spi_driver ir_spi_driver = {
	.probe = ir_spi_probe,
	.remove = ir_spi_remove,
	.id_table = ir_spi_ids,
	.driver = {
		.name = IR_SPI_DRIVER_NAME,
		.of_match_table = ir_spi_of_match,
	},
};

module_spi_driver(ir_spi_driver);

MODULE_AUTHOR("Andi Shyti <andi@etezian.org>");
MODULE_DESCRIPTION("SPI IR LED");
MODULE_LICENSE("GPL v2");
