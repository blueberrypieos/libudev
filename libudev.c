/*
 * SPDX-License-Identifier: BSD-2-Clause
 * Copyright (c) 2026 The Blueberry Pie OS Authors
 */

#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <pthread.h>
#include <limits.h>
#include <poll.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <linux/input.h>

#include "libudev.h"

#define UDEV_EXPORT __attribute__((visibility("default")))

#define INSTANCE_MASK 0xffff
#define NODE_DEVNUM(rdev) makedev(major(rdev), minor(rdev) & ~INSTANCE_MASK)

struct monitor_probe {
	dev_t devnum;
	ino_t ino;
	bool replaced, missing;
};

struct udev_list_entry {
	struct udev_list_entry *next;
	char *name;
	char *value;
};

struct udev {
	int refcount;
};

struct udev_device {
	int refcount;
	struct udev *udev;
	char *subsystem;
	char *devtype;
	char *sysname;
	char *sysnum;
	char *syspath;
	char *devpath;
	char *devnode;
	dev_t devnum;
	char *action;
	struct udev_list_entry *properties;
};

struct udev_enumerate {
	int refcount;
	struct udev *udev;
	struct udev_list_entry *subsystems;
	struct udev_list_entry *sysnames;
	struct udev_list_entry *devices;
};

struct udev_monitor {
	int refcount;
	struct udev *udev;
	int fds[2];
	struct udev_list_entry *subsystems;
	struct udev_list_entry *nodes;
	struct udev_list_entry *warned;
	pthread_t thread;
	pthread_mutex_t lock;
	pthread_cond_t wake;
	bool running, stop, notified;
	struct monitor_event *queue;
};

static const struct subsystem {
	const char *name;
	const char *dir;
	const char *patterns[3];
	const char *devtype;
} subsystems[] = {
	{ "input", "/dev/input", { "event[0-9]*", NULL }, NULL },
};
#define NSUBSYSTEMS (sizeof(subsystems) / sizeof(subsystems[0]))

static void
list_free(struct udev_list_entry *e)
{
	while (e) {
		struct udev_list_entry *next = e->next;
		free(e->name);
		free(e->value);
		free(e);
		e = next;
	}
}

static struct udev_list_entry *
list_entry_new(const char *name, const char *value)
{
	struct udev_list_entry *e = calloc(1, sizeof(*e));

	if (!e || !(e->name = strdup(name)) || (value && !(e->value = strdup(value)))) {
		if (e)
			free(e->name);
		free(e);
		return NULL;
	}
	return e;
}

static int
list_add(struct udev_list_entry **list, const char *name, const char *value)
{
	struct udev_list_entry **p;

	for (p = list; *p; p = &(*p)->next) {
		if (strcmp((*p)->name, name) == 0) {
			char *v = value ? strdup(value) : NULL;
			if (value && !v)
				return -1;
			free((*p)->value);
			(*p)->value = v;
			return 0;
		}
	}
	return (*p = list_entry_new(name, value)) ? 0 : -1;
}

static void
list_remove(struct udev_list_entry **list, const char *name)
{
	struct udev_list_entry **p, *e;

	for (p = list; *p; p = &(*p)->next) {
		if (strcmp((*p)->name, name) == 0) {
			e = *p;
			*p = e->next;
			e->next = NULL;
			list_free(e);
			return;
		}
	}
}

static const char *
list_get(struct udev_list_entry *e, const char *name)
{
	for (; e; e = e->next)
		if (strcmp(e->name, name) == 0)
			return e->value;
	return NULL;
}

static bool
list_has(struct udev_list_entry *e, const char *name)
{
	for (; e; e = e->next)
		if (strcmp(e->name, name) == 0)
			return true;
	return false;
}

UDEV_EXPORT struct udev_list_entry *
udev_list_entry_get_next(struct udev_list_entry *entry)
{
	return entry ? entry->next : NULL;
}

UDEV_EXPORT const char *
udev_list_entry_get_name(struct udev_list_entry *entry)
{
	return entry ? entry->name : NULL;
}

UDEV_EXPORT const char *
udev_list_entry_get_value(struct udev_list_entry *entry)
{
	return entry ? entry->value : NULL;
}

UDEV_EXPORT struct udev *
udev_new(void)
{
	struct udev *udev = calloc(1, sizeof(*udev));

	if (udev)
		udev->refcount = 1;
	return udev;
}

UDEV_EXPORT struct udev *
udev_ref(struct udev *udev)
{
	if (udev)
		__atomic_add_fetch(&udev->refcount, 1, __ATOMIC_RELAXED);
	return udev;
}

UDEV_EXPORT struct udev *
udev_unref(struct udev *udev)
{
	if (udev && __atomic_sub_fetch(&udev->refcount, 1, __ATOMIC_ACQ_REL) == 0)
		free(udev);
	return NULL;
}

#define NBITS(n) (((n) + 8 * sizeof(unsigned long) - 1) / (8 * sizeof(unsigned long)))
#define TEST(bits, b) (((bits)[(b) / (8 * sizeof(unsigned long))] >> \
	((b) % (8 * sizeof(unsigned long)))) & 1)

static ssize_t
input_sysctl(const char *num, const char *leaf, void *out, size_t capacity)
{
	char key[64];
	size_t size = 0;
	void *buf = out;
	int n, rc = 0;

	n = snprintf(key, sizeof(key), "kern.evdev.input.%s.%s", num, leaf);
	if (n < 0 || (size_t)n >= sizeof(key))
		return -ENAMETOOLONG;
	if (sysctlbyname(key, NULL, &size, NULL, 0) < 0)
		return -errno;
	if (size > capacity && !(buf = malloc(size)))
		return -ENOMEM;
	if (sysctlbyname(key, buf, &size, NULL, 0) < 0)
		rc = -errno;
	else if (buf != out)
		memcpy(out, buf, size < capacity ? size : capacity);
	if (buf != out)
		free(buf);
	return rc < 0 ? rc : (ssize_t)size;
}

static bool
node_gone(int error)
{
	return error == ENOENT || error == ENXIO || error == ENODEV;
}

static int
input_properties(struct udev_device *dev, int fd)
{
	unsigned long ev[NBITS(EV_MAX + 1)] = { 0 };
	unsigned long key[NBITS(KEY_MAX + 1)] = { 0 };
	unsigned long rel[NBITS(REL_MAX + 1)] = { 0 };
	unsigned long abs[NBITS(ABS_MAX + 1)] = { 0 };
	unsigned long prop[NBITS(INPUT_PROP_MAX + 1)] = { 0 };
	struct udev_list_entry **p = &dev->properties;
	bool any = false, keyboard, has_keys = false;
	bool rel_xy, abs_xy, mt, direct, pointer;
	bool mouse_button, touch, finger, pen, stylus, joystick_button = false;
	struct input_id id = { 0 };
	char name[256] = { 0 };
	bool have_id;
	int i;

	if (fd < 0) {
		const char *num = dev->sysnum;
		ssize_t rc;

		if ((rc = input_sysctl(num, "type_bits", ev, sizeof(ev))) < 0 ||
		    (TEST(ev, EV_KEY) && (rc = input_sysctl(num, "key_bits", key, sizeof(key))) < 0) ||
		    (TEST(ev, EV_REL) && (rc = input_sysctl(num, "rel_bits", rel, sizeof(rel))) < 0) ||
		    (TEST(ev, EV_ABS) && (rc = input_sysctl(num, "abs_bits", abs, sizeof(abs))) < 0) ||
		    (rc = input_sysctl(num, "props", prop, sizeof(prop))) < 0 ||
		    (rc = input_sysctl(num, "name", name, sizeof(name) - 1)) < 0 ||
		    (rc = input_sysctl(num, "id", &id, sizeof(id))) < 0)
			return rc;
		if ((size_t)rc != sizeof(id))
			return -EIO;
		have_id = true;
	} else {
		if (ioctl(fd, EVIOCGBIT(0, sizeof(ev)), ev) < 0 ||
		    (TEST(ev, EV_KEY) && ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key)), key) < 0) ||
		    (TEST(ev, EV_REL) && ioctl(fd, EVIOCGBIT(EV_REL, sizeof(rel)), rel) < 0) ||
		    (TEST(ev, EV_ABS) && ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs)), abs) < 0) ||
		    ioctl(fd, EVIOCGPROP(sizeof(prop)), prop) < 0)
			return errno ? -errno : -EIO;
		if (ioctl(fd, EVIOCGNAME(sizeof(name) - 1), name) < 0) {
			if (errno == EINTR || node_gone(errno))
				return -errno;
			name[0] = '\0';
		}
		have_id = ioctl(fd, EVIOCGID, &id) >= 0;
		if (!have_id && (errno == EINTR || node_gone(errno)))
			return -errno;
	}
	if (name[0]) {
		char quoted[sizeof(name) + 2];
		snprintf(quoted, sizeof(quoted), "\"%s\"", name);
		if (list_add(p, "NAME", quoted) < 0)
			return -ENOMEM;
	}
	if (have_id) {
		char product[32];
		snprintf(product, sizeof(product), "%x/%x/%x/%x", id.bustype, id.vendor, id.product,
		    id.version);
		if (list_add(p, "PRODUCT", product) < 0)
			return -ENOMEM;
	}

	rel_xy = TEST(ev, EV_REL) && TEST(rel, REL_X) && TEST(rel, REL_Y);
	abs_xy = TEST(ev, EV_ABS) && TEST(abs, ABS_X) && TEST(abs, ABS_Y);
	mt = TEST(ev, EV_ABS) && TEST(abs, ABS_MT_POSITION_X) && TEST(abs, ABS_MT_POSITION_Y);
	direct = TEST(prop, INPUT_PROP_DIRECT);
	pointer = TEST(prop, INPUT_PROP_POINTER);
	mouse_button = TEST(key, BTN_LEFT) || TEST(key, BTN_MOUSE);
	touch = TEST(key, BTN_TOUCH);
	finger = TEST(key, BTN_TOOL_FINGER) && !TEST(key, BTN_TOOL_PEN);
	pen = TEST(key, BTN_TOOL_PEN);
	stylus = TEST(key, BTN_STYLUS);
	keyboard = TEST(ev, EV_KEY);
	for (i = KEY_ESC; keyboard && i <= KEY_D; i++)
		keyboard = TEST(key, i);
	for (i = BTN_JOYSTICK; i < BTN_DIGI; i++)
		if (TEST(key, i))
			joystick_button = true;
	for (i = BTN_TRIGGER_HAPPY1; i <= BTN_TRIGGER_HAPPY40; i++)
		if (TEST(key, i))
			joystick_button = true;

#define SET(n) do { if (list_add(p, (n), "1") < 0) return -ENOMEM; any = true; } while (0)
	if (TEST(prop, INPUT_PROP_ACCELEROMETER)) {
		SET("ID_INPUT_ACCELEROMETER");
	} else if (abs_xy || mt) {
		if (pen || stylus)
			SET("ID_INPUT_TABLET");
		else if (finger && !direct)
			SET("ID_INPUT_TOUCHPAD");
		else if (mouse_button && !direct)
			SET("ID_INPUT_MOUSE");
		else if (pointer && touch && !direct)
			SET("ID_INPUT_TOUCHPAD");
		else if (touch || direct)
			SET("ID_INPUT_TOUCHSCREEN");
	}
	if (!any && joystick_button && !keyboard) {
		SET("ID_INPUT_JOYSTICK");
		goto done;
	}
	if (TEST(prop, INPUT_PROP_POINTING_STICK))
		SET("ID_INPUT_POINTINGSTICK");
	if (rel_xy && mouse_button)
		SET("ID_INPUT_MOUSE");

	if (TEST(ev, EV_KEY)) {
		for (i = KEY_ESC; i < BTN_MISC && !has_keys; i++)
			if (TEST(key, i))
				has_keys = true;
		for (i = KEY_OK; i < BTN_DPAD_UP && !has_keys; i++)
			if (TEST(key, i))
				has_keys = true;
		for (i = KEY_ALS_TOGGLE; i < BTN_TRIGGER_HAPPY && !has_keys; i++)
			if (TEST(key, i))
				has_keys = true;
		if (has_keys)
			SET("ID_INPUT_KEY");
		if (keyboard)
			SET("ID_INPUT_KEYBOARD");
	}
	if (TEST(ev, EV_SW))
		SET("ID_INPUT_SWITCH");
#undef SET
done:
	if (any && list_add(p, "ID_INPUT", "1") < 0)
		return -ENOMEM;
	return 0;
}

static const struct subsystem *
find_subsystem(const char *name)
{
	size_t i;

	for (i = 0; name && i < NSUBSYSTEMS; i++)
		if (strcmp(subsystems[i].name, name) == 0)
			return &subsystems[i];
	return NULL;
}

static bool
sysname_matches(const struct subsystem *s, const char *sysname)
{
	int i;

	for (i = 0; s->patterns[i]; i++)
		if (fnmatch(s->patterns[i], sysname, 0) == 0)
			return true;
	return false;
}

static int
set_sysnum(struct udev_device *dev, const char *sysname)
{
	const char *d = sysname + strlen(sysname);

	while (d > sysname && d[-1] >= '0' && d[-1] <= '9')
		d--;
	if (!*d)
		return 0;
	return (dev->sysnum = strdup(d)) ? 0 : -1;
}

static int
stat_node(const char *path, struct stat *st)
{
	int rc;

	do
		rc = stat(path, st);
	while (rc < 0 && errno == EINTR);
	return rc;
}

static int
input_device_properties(struct udev_device *dev, const struct stat *before,
    struct monitor_probe *expect)
{
	int mib[CTL_MAXNAME], fd, rc;
	size_t len = CTL_MAXNAME;
	struct stat st;

	if (sysctlnametomib("kern.evdev.input", mib, &len) == 0) {
		if (!dev->sysnum || strcmp(dev->sysname + strlen("event"), dev->sysnum) != 0)
			return -ENODEV;
		if (before->st_nlink == 0)
			return -EAGAIN;
		rc = input_properties(dev, -1);
		if (rc < 0 && (!expect || rc != -ENOENT))
			return rc;
		if (stat_node(dev->devnode, &st) < 0)
			return -errno;
		if (NODE_DEVNUM(st.st_rdev) != dev->devnum || st.st_ino != before->st_ino) {
			if (expect)
				expect->replaced = true;
			return -EAGAIN;
		}
		if (!S_ISCHR(st.st_mode) || st.st_nlink == 0)
			return -EAGAIN;
		if (expect)
			expect->missing = rc == -ENOENT;
		return rc;
	}
	if (errno != ENOENT)
		return -errno;

	fd = open(dev->devnode, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		rc = -errno;
	} else {
		if (expect && fstat(fd, &st) < 0)
			rc = -errno;
		else if (expect && (NODE_DEVNUM(st.st_rdev) != expect->devnum ||
		    st.st_ino != expect->ino || st.st_nlink == 0))
			rc = -EAGAIN;
		else
			rc = input_properties(dev, fd);
		close(fd);
	}
	if (rc == -ENOMEM || rc == -EINTR || node_gone(-rc))
		return rc;
	if (expect && (rc == -EAGAIN || rc == -EMFILE || rc == -ENFILE))
		return rc;
	return 0;
}

static struct udev_device *
device_new(struct udev *udev, const struct subsystem *s, const char *sysname,
    struct monitor_probe *expect)
{
	struct udev_device *dev;
	char path[PATH_MAX], num[32];
	struct stat st;
	int rc;

	if (!udev || !sysname_matches(s, sysname) || strchr(sysname, '/')) {
		errno = ENODEV;
		return NULL;
	}
	snprintf(path, sizeof(path), "%s/%s", s->dir, sysname);
	if (stat_node(path, &st) < 0)
		return NULL;
	if (!S_ISCHR(st.st_mode)) {
		errno = ENODEV;
		return NULL;
	}
	if (expect && (NODE_DEVNUM(st.st_rdev) != expect->devnum || st.st_ino != expect->ino)) {
		expect->replaced = true;
		errno = EAGAIN;
		return NULL;
	}
	dev = calloc(1, sizeof(*dev));
	if (!dev)
		return NULL;
	dev->refcount = 1;
	dev->udev = udev_ref(udev);
	dev->devnum = NODE_DEVNUM(st.st_rdev);
	dev->subsystem = strdup(s->name);
	dev->devtype = s->devtype ? strdup(s->devtype) : NULL;
	dev->sysname = strdup(sysname);
	dev->devnode = strdup(path);
	if (asprintf(&dev->syspath, "/sys/class/%s/%s", s->name, sysname) < 0)
		dev->syspath = NULL;
	if (asprintf(&dev->devpath, "/class/%s/%s", s->name, sysname) < 0)
		dev->devpath = NULL;
	if (!dev->subsystem || (s->devtype && !dev->devtype) || !dev->sysname ||
	    !dev->devnode || !dev->syspath || !dev->devpath || set_sysnum(dev, sysname) < 0)
		goto fail;
	snprintf(num, sizeof(num), "%u", major(dev->devnum));
	if (list_add(&dev->properties, "SUBSYSTEM", s->name) < 0 ||
	    list_add(&dev->properties, "DEVNAME", path) < 0 ||
	    list_add(&dev->properties, "DEVPATH", dev->devpath) < 0 ||
	    list_add(&dev->properties, "MAJOR", num) < 0)
		goto fail;
	snprintf(num, sizeof(num), "%u", minor(dev->devnum));
	if (list_add(&dev->properties, "MINOR", num) < 0 ||
	    (s->devtype && list_add(&dev->properties, "DEVTYPE", s->devtype) < 0))
		goto fail;
	if (strcmp(s->name, "input") == 0) {
		do
			rc = input_device_properties(dev, &st, expect);
		while (rc == -EINTR);
		if (rc < 0) {
			udev_device_unref(dev);
			errno = -rc;
			return NULL;
		}
	}
	return dev;
fail:
	udev_device_unref(dev);
	errno = ENOMEM;
	return NULL;
}

UDEV_EXPORT struct udev_device *
udev_device_ref(struct udev_device *dev)
{
	if (dev)
		dev->refcount++;
	return dev;
}

UDEV_EXPORT struct udev_device *
udev_device_unref(struct udev_device *dev)
{
	if (dev && --dev->refcount == 0) {
		udev_unref(dev->udev);
		free(dev->subsystem);
		free(dev->devtype);
		free(dev->sysname);
		free(dev->sysnum);
		free(dev->syspath);
		free(dev->devpath);
		free(dev->devnode);
		free(dev->action);
		list_free(dev->properties);
		free(dev);
	}
	return NULL;
}

UDEV_EXPORT struct udev *
udev_device_get_udev(struct udev_device *dev)
{
	return dev ? dev->udev : NULL;
}

UDEV_EXPORT struct udev_device *
udev_device_new_from_subsystem_sysname(struct udev *udev, const char *subsystem,
    const char *sysname)
{
	const struct subsystem *s = find_subsystem(subsystem);

	if (!s || !sysname) {
		errno = ENODEV;
		return NULL;
	}
	return device_new(udev, s, sysname, NULL);
}

UDEV_EXPORT struct udev_device *
udev_device_new_from_syspath(struct udev *udev, const char *syspath)
{
	const struct subsystem *s;
	char sub[64];
	int n = 0;

	if (!syspath) {
		errno = EINVAL;
		return NULL;
	}
	if (sscanf(syspath, "/sys/class/%63[^/]/%n", sub, &n) != 1 || n == 0 ||
	    !(s = find_subsystem(sub))) {
		errno = ENODEV;
		return NULL;
	}
	return device_new(udev, s, syspath + n, NULL);
}

UDEV_EXPORT struct udev_device *
udev_device_new_from_devnum(struct udev *udev, char type, dev_t devnum)
{
	size_t i;

	if (type != 'c') {
		errno = ENODEV;
		return NULL;
	}
	for (i = 0; i < NSUBSYSTEMS; i++) {
		const struct subsystem *s = &subsystems[i];
		DIR *d = opendir(s->dir);
		struct dirent *de;

		if (!d)
			continue;
		while ((de = readdir(d))) {
			char path[PATH_MAX];
			struct stat st;
			bool same;

			if (!sysname_matches(s, de->d_name))
				continue;
			snprintf(path, sizeof(path), "%s/%s", s->dir, de->d_name);
			if (stat_node(path, &st) < 0 || !S_ISCHR(st.st_mode))
				continue;
			same = major(st.st_rdev) == major(devnum) &&
			    (minor(st.st_rdev) & ~INSTANCE_MASK) ==
			    (minor(devnum) & ~INSTANCE_MASK);
			if (same) {
				struct udev_device *dev = device_new(udev, s, de->d_name, NULL);
				closedir(d);
				return dev;
			}
		}
		closedir(d);
	}
	errno = ENODEV;
	return NULL;
}

UDEV_EXPORT struct udev_device *
udev_device_get_parent(struct udev_device *dev)
{
	(void)dev;
	errno = ENOENT;
	return NULL;
}

UDEV_EXPORT struct udev_device *
udev_device_get_parent_with_subsystem_devtype(struct udev_device *dev,
    const char *subsystem, const char *devtype)
{
	(void)dev;
	(void)subsystem;
	(void)devtype;
	errno = ENOENT;
	return NULL;
}

UDEV_EXPORT const char *
udev_device_get_devpath(struct udev_device *dev)
{
	return dev ? dev->devpath : NULL;
}

UDEV_EXPORT const char *
udev_device_get_subsystem(struct udev_device *dev)
{
	return dev ? dev->subsystem : NULL;
}

UDEV_EXPORT const char *
udev_device_get_devtype(struct udev_device *dev)
{
	return dev ? dev->devtype : NULL;
}

UDEV_EXPORT const char *
udev_device_get_syspath(struct udev_device *dev)
{
	return dev ? dev->syspath : NULL;
}

UDEV_EXPORT const char *
udev_device_get_sysname(struct udev_device *dev)
{
	return dev ? dev->sysname : NULL;
}

UDEV_EXPORT const char *
udev_device_get_sysnum(struct udev_device *dev)
{
	return dev ? dev->sysnum : NULL;
}

UDEV_EXPORT const char *
udev_device_get_devnode(struct udev_device *dev)
{
	return dev ? dev->devnode : NULL;
}

UDEV_EXPORT int
udev_device_get_is_initialized(struct udev_device *dev)
{
	return dev != NULL;
}

UDEV_EXPORT struct udev_list_entry *
udev_device_get_properties_list_entry(struct udev_device *dev)
{
	return dev ? dev->properties : NULL;
}

UDEV_EXPORT const char *
udev_device_get_property_value(struct udev_device *dev, const char *key)
{
	return dev && key ? list_get(dev->properties, key) : NULL;
}

UDEV_EXPORT const char *
udev_device_get_driver(struct udev_device *dev)
{
	(void)dev;
	return NULL;
}

UDEV_EXPORT dev_t
udev_device_get_devnum(struct udev_device *dev)
{
	return dev ? dev->devnum : makedev(0, 0);
}

UDEV_EXPORT const char *
udev_device_get_action(struct udev_device *dev)
{
	return dev ? dev->action : NULL;
}

UDEV_EXPORT const char *
udev_device_get_sysattr_value(struct udev_device *dev, const char *sysattr)
{
	(void)dev;
	(void)sysattr;
	return NULL;
}

UDEV_EXPORT int
udev_device_has_tag(struct udev_device *dev, const char *tag)
{
	return dev && tag && (strcmp(tag, "seat") == 0 ||
	    (strcmp(tag, "master-of-seat") == 0 && dev->devtype));
}

#define MONITOR_PERIOD_MS 500

struct monitor_event {
	struct monitor_event *next;
	struct udev_device *dev;
};

static int
filter_add(struct udev_list_entry **list, const char *subsystem, const char *devtype)
{
	struct udev_list_entry **p;

	for (p = list; *p; p = &(*p)->next)
		if (strcmp((*p)->name, subsystem) == 0 &&
		    ((*p)->value ? devtype && strcmp((*p)->value, devtype) == 0 : !devtype))
			return 0;
	return (*p = list_entry_new(subsystem, devtype)) ? 0 : -1;
}

static bool
filter_matches(struct udev_list_entry *filter, const struct subsystem *s)
{
	for (; filter; filter = filter->next)
		if (strcmp(filter->name, s->name) == 0 && (!filter->value ||
		    (s->devtype && strcmp(filter->value, s->devtype) == 0)))
			return true;
	return false;
}

static int
scan_nodes(struct udev_list_entry *filter, struct udev_list_entry **out)
{
	struct udev_list_entry *nodes = NULL;
	size_t i;
	int rc = 0;

	for (i = 0; i < NSUBSYSTEMS && rc == 0; i++) {
		const struct subsystem *s = &subsystems[i];
		struct dirent *de;
		DIR *d;

		if (filter && !filter_matches(filter, s))
			continue;
		if (!(d = opendir(s->dir))) {
			if (errno != ENOENT)
				rc = -errno;
			continue;
		}
		for (;;) {
			char path[PATH_MAX], name[PATH_MAX], value[64];
			struct stat st;

			errno = 0;
			if (!(de = readdir(d))) {
				if (errno)
					rc = -errno;
				break;
			}
			if (!sysname_matches(s, de->d_name))
				continue;
			snprintf(path, sizeof(path), "%s/%s", s->dir, de->d_name);
			if (stat_node(path, &st) < 0) {
				if (errno == ENOENT)
					continue;
				rc = -errno;
				break;
			}
			if (!S_ISCHR(st.st_mode))
				continue;
			snprintf(name, sizeof(name), "%s/%s", s->name, de->d_name);
			snprintf(value, sizeof(value), "%lu:%llu", (unsigned long)NODE_DEVNUM(st.st_rdev),
			    (unsigned long long)st.st_ino);
			if (list_add(&nodes, name, value) < 0) {
				rc = -ENOMEM;
				break;
			}
		}
		closedir(d);
	}
	if (rc < 0) {
		list_free(nodes);
		return rc;
	}
	*out = nodes;
	return 0;
}

static struct udev_device *
device_removed(struct udev *udev, const struct subsystem *s, const char *sysname, dev_t devnum)
{
	struct udev_device *dev = calloc(1, sizeof(*dev));
	char path[PATH_MAX];

	if (!dev)
		return NULL;
	dev->refcount = 1;
	dev->udev = udev_ref(udev);
	dev->devnum = devnum;
	snprintf(path, sizeof(path), "%s/%s", s->dir, sysname);
	dev->subsystem = strdup(s->name);
	dev->devtype = s->devtype ? strdup(s->devtype) : NULL;
	dev->sysname = strdup(sysname);
	dev->devnode = strdup(path);
	if (asprintf(&dev->syspath, "/sys/class/%s/%s", s->name, sysname) < 0)
		dev->syspath = NULL;
	if (asprintf(&dev->devpath, "/class/%s/%s", s->name, sysname) < 0)
		dev->devpath = NULL;
	if (!dev->subsystem || (s->devtype && !dev->devtype) || !dev->sysname ||
	    !dev->devnode || !dev->syspath || !dev->devpath || set_sysnum(dev, sysname) < 0 ||
	    list_add(&dev->properties, "SUBSYSTEM", s->name) < 0 ||
	    list_add(&dev->properties, "DEVNAME", path) < 0)
		return udev_device_unref(dev);
	return dev;
}

static void
monitor_notify(struct udev_monitor *mon)
{
	char byte = 0;
	ssize_t n;

	if (mon->notified || !mon->queue)
		return;
	do
		n = send(mon->fds[1], &byte, 1, MSG_DONTWAIT);
	while (n < 0 && errno == EINTR);
	if (n == 1)
		mon->notified = true;
}

static void
monitor_consume(struct udev_monitor *mon)
{
	char byte;
	ssize_t n;

	if (!mon->notified)
		return;
	do
		n = recv(mon->fds[0], &byte, 1, MSG_DONTWAIT);
	while (n < 0 && errno == EINTR);
	mon->notified = false;
}

static int
monitor_queue(struct udev_monitor *mon, struct udev_device *dev, const char *action)
{
	struct monitor_event *ev, **p;

	if (!dev)
		return -1;
	if (!(dev->action = strdup(action)) || !(ev = calloc(1, sizeof(*ev)))) {
		udev_device_unref(dev);
		return -1;
	}
	ev->dev = dev;
	pthread_mutex_lock(&mon->lock);
	for (p = &mon->queue; *p; p = &(*p)->next)
		;
	*p = ev;
	monitor_notify(mon);
	pthread_mutex_unlock(&mon->lock);
	return 0;
}

static struct udev_device *
monitor_device(struct udev_monitor *mon, struct udev_list_entry *e, struct monitor_probe *probe)
{
	char *slash = strchr(e->name, '/'), *colon;
	struct udev_device *dev;

	probe->devnum = (dev_t)strtoul(e->value, &colon, 10);
	probe->ino = (ino_t)strtoull(colon + 1, NULL, 10);
	*slash = '\0';
	dev = device_new(mon->udev, find_subsystem(e->name), slash + 1, probe);
	*slash = '/';
	return dev;
}

static void
monitor_changes(struct udev_monitor *mon, struct udev_list_entry **old, struct udev_list_entry *now)
{
	struct udev_list_entry *e, *next;

	for (e = mon->warned; e; e = next) {
		const char *v = list_get(now, e->name);

		next = e->next;
		if (!v || strcmp(v, e->value) != 0)
			list_remove(&mon->warned, e->name);
	}
	for (e = *old; e; e = next) {
		const char *v = list_get(now, e->name);
		char *slash = strchr(e->name, '/');
		int rc;

		next = e->next;
		if (v && strcmp(v, e->value) == 0)
			continue;
		*slash = '\0';
		rc = monitor_queue(mon, device_removed(mon->udev, find_subsystem(e->name),
		    slash + 1, (dev_t)strtoul(e->value, NULL, 10)), "remove");
		*slash = '/';
		if (rc == 0)
			list_remove(old, e->name);
	}
	for (e = now; e; e = e->next) {
		struct monitor_probe probe = { 0 };
		struct udev_device *dev;

		if (list_has(*old, e->name))
			continue;
		dev = monitor_device(mon, e, &probe);
		if (!dev) {
			if (probe.missing && !list_has(mon->warned, e->name) &&
			    list_add(&mon->warned, e->name, e->value) == 0)
				fprintf(stderr, "libudev: /dev/%s: waiting for kern.evdev.input.%s properties\n",
				    e->name, e->name + strlen("input/event"));
			continue;
		}
		list_remove(&mon->warned, e->name);
		if (list_add(old, e->name, e->value) < 0) {
			udev_device_unref(dev);
			continue;
		}
		if (monitor_queue(mon, dev, "add") < 0)
			list_remove(old, e->name);
	}
}

static void *
monitor_thread(void *arg)
{
	struct udev_monitor *mon = arg;
	struct udev_list_entry *old = mon->nodes, *now;
	const struct timespec period = {
		.tv_sec = MONITOR_PERIOD_MS / 1000,
		.tv_nsec = (MONITOR_PERIOD_MS % 1000) * 1000000L,
	};

	mon->nodes = NULL;
	pthread_mutex_lock(&mon->lock);
	while (!mon->stop) {
		pthread_cond_timedwait_relative_np(&mon->wake, &mon->lock, &period);
		if (mon->stop)
			break;
		pthread_mutex_unlock(&mon->lock);
		if (scan_nodes(mon->subsystems, &now) == 0) {
			monitor_changes(mon, &old, now);
			list_free(now);
		}
		pthread_mutex_lock(&mon->lock);
		monitor_notify(mon);
	}
	pthread_mutex_unlock(&mon->lock);
	list_free(old);
	return NULL;
}

UDEV_EXPORT struct udev_monitor *
udev_monitor_new_from_netlink(struct udev *udev, const char *name)
{
	struct udev_monitor *mon;

	if (!udev || !name) {
		errno = EINVAL;
		return NULL;
	}
	mon = calloc(1, sizeof(*mon));
	if (!mon)
		return NULL;
	if (socketpair(AF_UNIX, SOCK_STREAM, 0, mon->fds) < 0) {
		free(mon);
		return NULL;
	}
	fcntl(mon->fds[0], F_SETFD, FD_CLOEXEC);
	fcntl(mon->fds[1], F_SETFD, FD_CLOEXEC);
	fcntl(mon->fds[0], F_SETFL, O_NONBLOCK);
	fcntl(mon->fds[1], F_SETFL, O_NONBLOCK);
	pthread_mutex_init(&mon->lock, NULL);
	pthread_cond_init(&mon->wake, NULL);
	mon->refcount = 1;
	mon->udev = udev_ref(udev);
	return mon;
}

UDEV_EXPORT struct udev_monitor *
udev_monitor_ref(struct udev_monitor *mon)
{
	if (mon)
		mon->refcount++;
	return mon;
}

UDEV_EXPORT struct udev_monitor *
udev_monitor_unref(struct udev_monitor *mon)
{
	struct monitor_event *ev;

	if (mon && --mon->refcount == 0) {
		if (mon->running) {
			pthread_mutex_lock(&mon->lock);
			mon->stop = true;
			pthread_cond_signal(&mon->wake);
			pthread_mutex_unlock(&mon->lock);
			pthread_join(mon->thread, NULL);
		}
		while ((ev = mon->queue)) {
			mon->queue = ev->next;
			udev_device_unref(ev->dev);
			free(ev);
		}
		pthread_cond_destroy(&mon->wake);
		pthread_mutex_destroy(&mon->lock);
		close(mon->fds[0]);
		close(mon->fds[1]);
		list_free(mon->subsystems);
		list_free(mon->warned);
		udev_unref(mon->udev);
		free(mon);
	}
	return NULL;
}

UDEV_EXPORT int
udev_monitor_enable_receiving(struct udev_monitor *mon)
{
	struct udev_list_entry *e, *next;
	int rc;

	if (!mon)
		return -EINVAL;
	if (mon->running)
		return 0;
	if ((rc = scan_nodes(mon->subsystems, &mon->nodes)) < 0)
		return rc;
	for (e = mon->nodes; e; e = next) {
		struct monitor_probe probe = { 0 };
		struct udev_device *dev = monitor_device(mon, e, &probe);

		next = e->next;
		if (dev)
			udev_device_unref(dev);
		else if (!probe.replaced)
			list_remove(&mon->nodes, e->name);
	}
	if ((rc = pthread_create(&mon->thread, NULL, monitor_thread, mon)) != 0) {
		list_free(mon->nodes);
		mon->nodes = NULL;
		return -rc;
	}
	mon->running = true;
	return 0;
}

UDEV_EXPORT int
udev_monitor_get_fd(struct udev_monitor *mon)
{
	return mon ? mon->fds[0] : -EINVAL;
}

UDEV_EXPORT struct udev_device *
udev_monitor_receive_device(struct udev_monitor *mon)
{
	struct monitor_event *ev;
	struct udev_device *dev;
	struct pollfd pfd;
	int flags;

	if (!mon) {
		errno = EINVAL;
		return NULL;
	}
	for (;;) {
		pthread_mutex_lock(&mon->lock);
		if ((ev = mon->queue)) {
			mon->queue = ev->next;
			dev = ev->dev;
			free(ev);
			if (mon->queue)
				monitor_notify(mon);
			else
				monitor_consume(mon);
			pthread_mutex_unlock(&mon->lock);
			return dev;
		}
		pthread_mutex_unlock(&mon->lock);
		if ((flags = fcntl(mon->fds[0], F_GETFL)) < 0)
			return NULL;
		if (flags & O_NONBLOCK) {
			errno = EAGAIN;
			return NULL;
		}
		pfd.fd = mon->fds[0];
		pfd.events = POLLIN;
		pfd.revents = 0;
		if (poll(&pfd, 1, -1) < 0)
			return NULL;
	}
}

UDEV_EXPORT int
udev_monitor_filter_add_match_subsystem_devtype(struct udev_monitor *mon,
    const char *subsystem, const char *devtype)
{
	if (!mon || !subsystem)
		return -EINVAL;
	if (mon->running)
		return -EBUSY;
	return filter_add(&mon->subsystems, subsystem, devtype) < 0 ? -ENOMEM : 0;
}

UDEV_EXPORT struct udev_enumerate *
udev_enumerate_new(struct udev *udev)
{
	struct udev_enumerate *e;

	if (!udev) {
		errno = EINVAL;
		return NULL;
	}
	e = calloc(1, sizeof(*e));
	if (!e)
		return NULL;
	e->refcount = 1;
	e->udev = udev_ref(udev);
	return e;
}

UDEV_EXPORT struct udev_enumerate *
udev_enumerate_ref(struct udev_enumerate *e)
{
	if (e)
		e->refcount++;
	return e;
}

UDEV_EXPORT struct udev_enumerate *
udev_enumerate_unref(struct udev_enumerate *e)
{
	if (e && --e->refcount == 0) {
		list_free(e->subsystems);
		list_free(e->sysnames);
		list_free(e->devices);
		udev_unref(e->udev);
		free(e);
	}
	return NULL;
}

UDEV_EXPORT int
udev_enumerate_add_match_subsystem(struct udev_enumerate *e, const char *subsystem)
{
	if (!e)
		return -EINVAL;
	return subsystem && list_add(&e->subsystems, subsystem, NULL) < 0 ? -ENOMEM : 0;
}

UDEV_EXPORT int
udev_enumerate_add_match_sysname(struct udev_enumerate *e, const char *sysname)
{
	if (!e)
		return -EINVAL;
	return sysname && list_add(&e->sysnames, sysname, NULL) < 0 ? -ENOMEM : 0;
}

static int
name_cmp(const void *a, const void *b)
{
	const char *x = *(const char *const *)a, *y = *(const char *const *)b;
	size_t i = 0;

	while (x[i] && x[i] == y[i] && !(x[i] >= '0' && x[i] <= '9'))
		i++;
	if (x[i] >= '0' && x[i] <= '9' && y[i] >= '0' && y[i] <= '9') {
		long nx = strtol(x + i, NULL, 10), ny = strtol(y + i, NULL, 10);
		if (nx != ny)
			return nx < ny ? -1 : 1;
	}
	return strcmp(x, y);
}

UDEV_EXPORT int
udev_enumerate_scan_devices(struct udev_enumerate *e)
{
	size_t i;

	if (!e)
		return -EINVAL;
	list_free(e->devices);
	e->devices = NULL;
	for (i = 0; i < NSUBSYSTEMS; i++) {
		const struct subsystem *s = &subsystems[i];
		struct udev_list_entry *m;
		struct dirent *de;
		char **names = NULL;
		size_t n = 0, j;
		int rc = 0;
		DIR *d;

		if (e->subsystems && !list_has(e->subsystems, s->name))
			continue;
		if (!(d = opendir(s->dir))) {
			if (errno == ENOENT)
				continue;
			rc = -errno;
			list_free(e->devices);
			e->devices = NULL;
			return rc;
		}
		for (;;) {
			bool want;
			char **more;

			errno = 0;
			if (!(de = readdir(d))) {
				if (errno)
					rc = -errno;
				break;
			}
			want = sysname_matches(s, de->d_name);
			if (want && e->sysnames) {
				want = false;
				for (m = e->sysnames; m; m = m->next)
					if (fnmatch(m->name, de->d_name, 0) == 0)
						want = true;
			}
			if (!want)
				continue;
			more = realloc(names, (n + 1) * sizeof(*names));
			if (more)
				names = more;
			if (!more || !(more[n] = strdup(de->d_name))) {
				rc = -ENOMEM;
				break;
			}
			n++;
		}
		closedir(d);
		qsort(names, n, sizeof(*names), name_cmp);
		for (j = 0; j < n; j++) {
			char path[PATH_MAX];
			snprintf(path, sizeof(path), "/sys/class/%s/%s", s->name, names[j]);
			if (rc == 0 && list_add(&e->devices, path, NULL) < 0)
				rc = -ENOMEM;
			free(names[j]);
		}
		free(names);
		if (rc < 0) {
			list_free(e->devices);
			e->devices = NULL;
			return rc;
		}
	}
	return 0;
}

UDEV_EXPORT struct udev_list_entry *
udev_enumerate_get_list_entry(struct udev_enumerate *e)
{
	return e ? e->devices : NULL;
}
