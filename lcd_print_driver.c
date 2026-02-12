#include <linux/module.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/fs.h>
#include <linux/cdev.h>
#include <linux/uaccess.h>
#include <linux/i2c.h>
#include <linux/delay.h>
#include <linux/slab.h>
#include <linux/device.h>
#include <linux/workqueue.h>

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Studentas");

#define DEVICE_NAME "lcd_i2c"

#define LCD_ENABLE    0x04
#define LCD_RW	      0x02
#define LCD_RS	      0x01
#define LCD_BACKLIGHT 0x08

struct lcd_dev_t {
	struct i2c_client *client;
	struct cdev cdev;
	struct class *class;
	dev_t dev_num;

	char lcd_data[256];
	ssize_t lcd_data_len;

	struct delayed_work refresh_work;
	struct mutex lock;

	int current_page;
};

static struct lcd_dev_t *lcd_dev;

static const unsigned char lt_chars[8][8] = {
	{ 0x00, 0x0E, 0x01, 0x0F, 0x11, 0x0F, 0x02, 0x01 }, //  ą
	{ 0x0A, 0x04, 0x00, 0x0E, 0x11, 0x10, 0x11, 0x0E }, //  č
	{ 0x00, 0x0E, 0x11, 0x1F, 0x10, 0x0E, 0x02, 0x01 }, //  ę
	{ 0x04, 0x00, 0x0E, 0x11, 0x1F, 0x10, 0x0E, 0x00 }, //  ė
	{ 0x04, 0x00, 0x0C, 0x04, 0x04, 0x04, 0x0E, 0x02 }, //  į
	{ 0x0A, 0x04, 0x00, 0x0E, 0x10, 0x0E, 0x01, 0x1E }, //  š
	{ 0x00, 0x11, 0x11, 0x11, 0x13, 0x0D, 0x02, 0x01 }, //  ų
	{ 0x00, 0x0E, 0x00, 0x11, 0x11, 0x11, 0x13, 0x0D } //ū
	//{ 0x00, 0x0E, 0x11, 0x10, 0x08, 0x04, 0x02, 0x01 } // ž (as 'z')
};

static int lcd_i2c_write(struct i2c_client *client, unsigned char data)
{
	return i2c_master_send(client, &data, 1);
}

static int lcd_pulse_enable(struct i2c_client *client, unsigned char data)
{
	int ret;
	ret = lcd_i2c_write(client, data | LCD_ENABLE);
	if (ret < 0)
		return ret;

	udelay(500);

	ret = lcd_i2c_write(client, data & ~LCD_ENABLE);
	if (ret < 0)
		return ret;

	udelay(500);
	return 0;
}

static int lcd_send_byte(struct i2c_client *client, unsigned char val, int mode)
{
	unsigned char high = (val & 0xF0) | mode | LCD_BACKLIGHT;
	unsigned char low  = ((val << 4) & 0xF0) | mode | LCD_BACKLIGHT;
	int ret;

	ret = lcd_i2c_write(client, high);
	if (ret < 0)
		return ret;

	ret = lcd_pulse_enable(client, high);
	if (ret < 0)
		return ret;

	ret = lcd_i2c_write(client, low);
	if (ret < 0)
		return ret;

	return lcd_pulse_enable(client, low);
}

static int lcd_clear(struct i2c_client *client)
{
	return lcd_send_byte(client, 0x01, 0);
}

static int lcd_init_sequence(struct i2c_client *client)
{
	int ret = lcd_send_byte(client, 0x33, 0);
	if (ret < 0) {
		pr_err("LCD Driver: Initialization failed. Check wiring or address!\n");
		return ret;
	}
	msleep(5);
	lcd_send_byte(client, 0x32, 0); // Perjungiam į 4-bit
	msleep(5);
	lcd_send_byte(client, 0x28, 0); // 4-bit, 2 lines
	lcd_send_byte(client, 0x0C, 0); // Display ON, Cursor OFF
	lcd_send_byte(client, 0x06, 0); // Auto increment
	lcd_clear(client);
	return ret;
}
static void lcd_load_custom_chars(struct i2c_client *client)
{
	int i, j;
	// Set CGRAM address to 0x00 (Command 0x40)
	lcd_send_byte(client, 0x40, 0);

	// Send pixels row by row
	for (i = 0; i < 8; i++) {
		for (j = 0; j < 8; j++) {
			lcd_send_byte(client, lt_chars[i][j], 1); // 1 = Data
		}
	}
	// Return to normal writing mode (DDRAM)
	lcd_send_byte(client, 0x80, 0);
}
static int lcd_loc(struct i2c_client *client, int line)
{
	return lcd_send_byte(client, line == 0 ? 0x80 : 0xC0, 0);
}

static int lcd_newpage(struct i2c_client *client)
{
	lcd_clear(client);
	lcd_loc(client, 0);
	return 0;
}

static int lcd_pages(struct i2c_client *client, int count)
{
	if (count % 16 != 0 || count == 0)
		return 0;
	if (count / 16 % 2 == 0)
		lcd_newpage(client);

	lcd_loc(client, count / 16 % 2);
	return 0;
}

static int get_lt_char_code(unsigned char c, unsigned char next, int *skip)
{
	*skip = 0;

	if (c < 0xC3 || c > 0xC5)
		return -1;
	if (c == 0xC4 && next == 0x85) {
		*skip = 1;
		return 0;
	}
	if (c == 0xC4 && next == 0x8D) {
		*skip = 1;
		return 1;
	}
	if (c == 0xC4 && next == 0x99) {
		*skip = 1;
		return 2;
	}
	if (c == 0xC4 && next == 0x97) {
		*skip = 1;
		return 3;
	}
	if (c == 0xC4 && next == 0xAF) {
		*skip = 1;
		return 4;
	}
	if (c == 0xC5 && next == 0xA1) {
		*skip = 1;
		return 5;
	}
	if (c == 0xC5 && next == 0xB3) {
		*skip = 1;
		return 6;
	}
	if (c == 0xC5 && next == 0xAB) {
		*skip = 1;
		return 7;
	}

	if (c == 0xC5 && next == 0xBE) {
		*skip = 1;
		return 'z';
	}
	return -1;
}
static void lcd_work_handler(struct work_struct *work)
{
	struct lcd_dev_t *dev = container_of(work, struct lcd_dev_t, refresh_work.work);
	int start_pos;
	int end_pos;
	int total_pages;
	int visual_count = 0;
	int j;

	mutex_lock(&dev->lock);

	total_pages = (dev->lcd_data_len + 31) / 32;
	if (total_pages == 0) {
		mutex_unlock(&dev->lock);
		return;
	}

	start_pos = dev->current_page * 32;
	end_pos	  = start_pos + 32;
	if (end_pos > dev->lcd_data_len)
		end_pos = dev->lcd_data_len;

	lcd_clear(dev->client);
	lcd_loc(dev->client, 0);
	unsigned char c, next;
	int skip, custom_code;
	for (j = start_pos; j < end_pos; j++) {
		c	    = dev->lcd_data[j];
		next	    = 0;
		skip	    = 0;
		custom_code = 0;
		if (c == '\n')
			continue;

		if (j + 1 < dev->lcd_data_len)
			next = dev->lcd_data[j + 1];
		lcd_pages(dev->client, visual_count);
		custom_code = get_lt_char_code(c, next, &skip);

		if (custom_code != -1) {
			lcd_send_byte(dev->client, custom_code, 1);
			j += skip;
		} else {
			lcd_send_byte(dev->client, c, 1);
		}
		visual_count++;
	}

	dev->current_page++;

	if (dev->current_page >= total_pages) {
		dev->current_page = 0;
	}
	mutex_unlock(&dev->lock);
	schedule_delayed_work(&dev->refresh_work, msecs_to_jiffies(3500));
}
static int lcd_dev_open(struct inode *in, struct file *f)
{
	return 0;
}

static ssize_t lcd_dev_read(struct file *file, char __user *buf, size_t count, loff_t *ppos)
{
	struct lcd_dev_t *dev = lcd_dev;
	int bytes_to_read;

	mutex_lock(&dev->lock);

	if (*ppos >= dev->lcd_data_len) {
		mutex_unlock(&dev->lock);
		return 0;
	}

	bytes_to_read = dev->lcd_data_len - *ppos;
	if (count < bytes_to_read)
		bytes_to_read = count;

	if (copy_to_user(buf, dev->lcd_data + *ppos, bytes_to_read)) {
		mutex_unlock(&dev->lock);
		return -EFAULT;
	}
	*ppos += bytes_to_read;

	mutex_unlock(&dev->lock);
	return bytes_to_read;
}

static ssize_t lcd_dev_write(struct file *file, const char __user *buf, size_t count, loff_t *ppos)
{
	struct lcd_dev_t *dev = lcd_dev;
	char kbuf[512];

	if (count > sizeof(kbuf) - 1) {
		pr_info("LCD Driver: Input data too long\n");
		return -EFAULT;
	}
	if (count > 255) {
		pr_info("LCD Driver: Max 255 characters allowed\n");
		kbuf[255] = '\0';
	}
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;

	mutex_lock(&dev->lock);

	// Cancel existing work
	cancel_delayed_work_sync(&dev->refresh_work);

	strncpy(dev->lcd_data, kbuf, sizeof(dev->lcd_data) - 1);
	dev->lcd_data[sizeof(dev->lcd_data) - 1] = '\0';
	dev->lcd_data_len			 = strlen(dev->lcd_data);
	dev->current_page			 = 0;

	schedule_delayed_work(&dev->refresh_work, 0);

	mutex_unlock(&dev->lock);

	return count;
}

static struct file_operations fops = {
	.owner = THIS_MODULE,
	.open  = lcd_dev_open,
	.read  = lcd_dev_read,
	.write = lcd_dev_write,
};

static int lcd_probe(struct i2c_client *client)
{
	int ret;

	pr_info("LCD Driver: Probing address 0x%02x\n", client->addr);

	lcd_dev = kzalloc(sizeof(struct lcd_dev_t), GFP_KERNEL);
	if (!lcd_dev)
		return -ENOMEM;

	lcd_dev->client	      = client;
	lcd_dev->current_page = 0;
	mutex_init(&lcd_dev->lock);

	INIT_DELAYED_WORK(&lcd_dev->refresh_work, lcd_work_handler);

	ret = lcd_init_sequence(client);
	if (ret < 0) {
		kfree(lcd_dev);
		return ret;
	}
	lcd_load_custom_chars(client);
	ret = alloc_chrdev_region(&lcd_dev->dev_num, 0, 1, DEVICE_NAME);
	if (ret < 0) {
		kfree(lcd_dev);
		return ret;
	}

	cdev_init(&lcd_dev->cdev, &fops);
	ret = cdev_add(&lcd_dev->cdev, lcd_dev->dev_num, 1);
	if (ret < 0) {
		unregister_chrdev_region(lcd_dev->dev_num, 1);
		kfree(lcd_dev);
		return ret;
	}

	lcd_dev->class = class_create("lcd_class");
	if (IS_ERR(lcd_dev->class)) {
		cdev_del(&lcd_dev->cdev);
		unregister_chrdev_region(lcd_dev->dev_num, 1);
		kfree(lcd_dev);
		return PTR_ERR(lcd_dev->class);
	}

	device_create(lcd_dev->class, NULL, lcd_dev->dev_num, NULL, DEVICE_NAME);

	pr_info("LCD Driver: Registered /dev/%s\n", DEVICE_NAME);
	return 0;
}

static void lcd_remove(struct i2c_client *client)
{
	cancel_delayed_work_sync(&lcd_dev->refresh_work);
	lcd_send_byte(client, 0x01, 0);

	device_destroy(lcd_dev->class, lcd_dev->dev_num);
	class_destroy(lcd_dev->class);
	cdev_del(&lcd_dev->cdev);
	unregister_chrdev_region(lcd_dev->dev_num, 1);
	kfree(lcd_dev);

	pr_info("LCD Driver: Removed\n");
}

static const struct of_device_id lcd_dt_ids[] = { { .compatible = "my-simple-lcd" }, {} };
MODULE_DEVICE_TABLE(of, lcd_dt_ids);

static const struct i2c_device_id lcd_id[] = { { "my-simple-lcd", 0 }, {} };
MODULE_DEVICE_TABLE(i2c, lcd_id);

static struct i2c_driver lcd_driver = {
    .driver = {
        .name = "lcd_i2c_driver",
        .of_match_table = lcd_dt_ids,
    },
    .probe = lcd_probe,
    .remove = lcd_remove,
    .id_table = lcd_id,
};

module_i2c_driver(lcd_driver);