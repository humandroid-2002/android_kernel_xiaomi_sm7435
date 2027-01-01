// SPDX-License-Identifier: GPL-2.0
/*
 * /proc/bootconfig - Extra boot configuration
 */
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/printk.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/bootconfig.h>
#include <linux/export.h>
#include <linux/slab.h>

static char *saved_boot_config;

#if defined(CONFIG_BOOTCONFIG_HWC_IS_PRODUCT_SKU)
static bool hwc_aosp_rom;

bool hwc_is_aosp_rom(void)
{
	return hwc_aosp_rom;
}
EXPORT_SYMBOL_GPL(hwc_is_aosp_rom);
#endif

static int boot_config_proc_show(struct seq_file *m, void *v)
{
	if (saved_boot_config)
		seq_puts(m, saved_boot_config);
	return 0;
}

/* Rest size of buffer */
#define rest(dst, end) ((end) > (dst) ? (end) - (dst) : 0)

/* Return the needed total length if @size is 0 */
static int __init copy_xbc_key_value_list(char *dst, size_t size)
{
	struct xbc_node *leaf, *vnode;
	char *key, *end = dst + size;
	const char *val;
	char q;
	int ret = 0;

	key = kzalloc(XBC_KEYLEN_MAX, GFP_KERNEL);
	if (!key)
		return -ENOMEM;

	xbc_for_each_key_value(leaf, val) {
		ret = xbc_node_compose_key(leaf, key, XBC_KEYLEN_MAX);
		if (ret < 0)
			break;
		ret = snprintf(dst, rest(dst, end), "%s = ", key);
		if (ret < 0)
			break;
		dst += ret;
		vnode = xbc_node_get_child(leaf);
		if (vnode) {
			xbc_array_for_each_value(vnode, val) {
				if (strchr(val, '"'))
					q = '\'';
				else
					q = '"';
				ret = snprintf(dst, rest(dst, end), "%c%s%c%s",
					q, val, q, xbc_node_is_array(vnode) ? ", " : "\n");
				if (ret < 0)
					goto out;
				dst += ret;
			}
		} else {
			ret = snprintf(dst, rest(dst, end), "\"\"\n");
			if (ret < 0)
				break;
			dst += ret;
		}
	}
out:
	kfree(key);

	return ret < 0 ? ret : dst - (end - size);
}

#if defined(CONFIG_BOOTCONFIG_HWC_IS_PRODUCT_SKU)
static bool __init cmdline_param_value(const char *key, const char **value,
				       size_t *value_len)
{
	const char *p = boot_command_line;
	size_t key_len = strlen(key);

	while (p && *p) {
		const char *end;

		while (*p == ' ' || *p == '\t')
			p++;
		if (!*p)
			break;

		end = p;
		while (*end && *end != ' ' && *end != '\t')
			end++;

		if ((size_t)(end - p) > key_len && !strncmp(p, key, key_len) &&
		    p[key_len] == '=') {
			*value = p + key_len + 1;
			*value_len = end - *value;
			return true;
		}

		p = end;
	}

	return false;
}

static bool __init cmdline_value_has_aosp_marker(const char *value, size_t len)
{
	static const char * const markers[] = {
		"lineage", "aosp", "zeroone", "lunaris", "crdroid",
		"evolution", "rising", "pixel", "aosip", "nameless",
		"halcyon", "resurrected", "remix", "official", "unofficial",
		"coloros", "gwen",
	};
	size_t i, j, digits;

	for (i = 0; i < ARRAY_SIZE(markers); i++) {
		size_t marker_len = strlen(markers[i]);

		for (j = 0; j + marker_len <= len; j++) {
			if (!strncasecmp(value + j, markers[i], marker_len))
				return true;
		}
	}

	if (!len || value[0] < '0' || value[0] > '9')
		return false;

	i = 0;
	while (i < len && value[i] >= '0' && value[i] <= '9')
		i++;
	if (i >= len || value[i] != '.')
		return false;
	i++;

	digits = 0;
	while (i < len && value[i] >= '0' && value[i] <= '9') {
		i++;
		digits++;
	}
	if (!digits || i >= len || value[i] != '-')
		return false;
	i++;

	digits = 0;
	while (digits < 8 && i < len && value[i] >= '0' && value[i] <= '9') {
		i++;
		digits++;
	}

	return digits == 8;
}

static bool __init hwc_override_needed(void)
{
	static const char * const fingerprint_keys[] = {
		"bootinfo.fingerprint",
		"swinfo.fingerprint",
		"mtdoops.fingerprint",
	};
	const char *value;
	size_t value_len;
	int i;
	bool has_fingerprint = false;

	if (cmdline_param_value("androidboot.hwc_is_product_sku",
				&value, &value_len) && value_len == 1) {
		if (value[0] == '1')
			return true;
		if (value[0] == '0')
			return false;
	}

	for (i = 0; i < ARRAY_SIZE(fingerprint_keys); i++) {
		if (cmdline_param_value(fingerprint_keys[i], &value, &value_len)) {
			if (value_len)
				has_fingerprint = true;
			if (cmdline_value_has_aosp_marker(value, value_len))
				return true;
		}
	}

	return !has_fingerprint;
}
#endif

static int __init proc_boot_config_init(void)
{
	int len;
#if defined(CONFIG_BOOTCONFIG_HWC_IS_PRODUCT_SKU)
	const char *HWC_KEY = "androidboot.hwc = ";
	const char *SKU_KEY = "androidboot.product.hardware.sku = ";
	char hwc_value[64] = { 0 };
	char *hwc_line, *hwc_quote_start, *hwc_quote_end;
	char *sku_line, *sku_quote_start, *sku_quote_end;
	size_t hwc_len, sku_old_len, sku_new_len;
#endif

#if defined(CONFIG_BOOTCONFIG_HWC_IS_PRODUCT_SKU)
	hwc_aosp_rom = hwc_override_needed();
#endif

	len = copy_xbc_key_value_list(NULL, 0);
	if (len < 0)
		return len;

	if (len > 0) {
		saved_boot_config = kzalloc(len + 1, GFP_KERNEL);
		if (!saved_boot_config)
			return -ENOMEM;

		len = copy_xbc_key_value_list(saved_boot_config, len + 1);
		if (len < 0) {
			kfree(saved_boot_config);
			return len;
		}

#if defined(CONFIG_BOOTCONFIG_HWC_IS_PRODUCT_SKU)
		if (hwc_aosp_rom) {
			hwc_line = strstr(saved_boot_config, HWC_KEY);
			if (!hwc_line)
				goto skip;

			hwc_quote_start = strchr(hwc_line, '"');
			if (!hwc_quote_start)
				goto skip;
			hwc_quote_start++;
			hwc_quote_end = strchr(hwc_quote_start, '"');
			if (!hwc_quote_end || hwc_quote_end <= hwc_quote_start)
				goto skip;

			hwc_len = hwc_quote_end - hwc_quote_start;
			if (hwc_len >= sizeof(hwc_value))
				hwc_len = sizeof(hwc_value) - 1;
			strncpy(hwc_value, hwc_quote_start, hwc_len);
			hwc_value[hwc_len] = '\0';
			if (!hwc_value[0])
				goto skip;

			sku_line = strstr(saved_boot_config, SKU_KEY);
			if (!sku_line)
				goto skip;

			sku_quote_start = strchr(sku_line, '"');
			if (!sku_quote_start)
				goto skip;
			sku_quote_start++;
			sku_quote_end = strchr(sku_quote_start, '"');
			if (!sku_quote_end || sku_quote_end <= sku_quote_start)
				goto skip;

			sku_old_len = sku_quote_end - sku_quote_start;
			sku_new_len = strlen(hwc_value);
			if (sku_new_len <= sku_old_len) {
				memmove(sku_quote_start + sku_new_len, sku_quote_end,
					strlen(sku_quote_end) + 1);
				memcpy(sku_quote_start, hwc_value, sku_new_len);
			} else {
				memcpy(sku_quote_start, hwc_value, sku_old_len);
			}
		}
#endif
	skip:;
	}

	proc_create_single("bootconfig", 0, NULL, boot_config_proc_show);

	return 0;
}
fs_initcall(proc_boot_config_init);
