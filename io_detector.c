#include <linux/atomic.h>
#include <linux/bio.h>
#include <linux/blkdev.h>
#include <linux/device-mapper.h>
#include <linux/init.h>
#include <linux/interval_tree_generic.h>
#include <linux/module.h>
#include <linux/printk.h>
#include <linux/rbtree.h>
#include <linux/slab.h>
#include <linux/spinlock.h>

#define MODULE_NAME "mytarget"

MODULE_LICENSE("GPL");
MODULE_AUTHOR("TheIrishMan05");
MODULE_DESCRIPTION("YADRO TRAID test-case: i/o race-condition detector");

struct custom_c {
  struct dm_dev *dev;
  sector_t start;

  spinlock_t lock;
  struct rb_root_cached active_ios;
  atomic64_t next_io_id;
};

struct active_io {
  struct rb_node rb;

  sector_t start;
  sector_t last;
  sector_t subtree_last;

  bool is_write;
  u64 id;
};

struct custom_io {
  struct custom_c *cc;
  struct active_io *active;
};

#define ACTIVE_IO_START(n) ((n)->start)
#define ACTIVE_IO_LAST(n) ((n)->last)

INTERVAL_TREE_DEFINE(struct active_io, rb, sector_t, subtree_last,
                     ACTIVE_IO_START, ACTIVE_IO_LAST, static, active_io_tree)

static bool is_read_or_write(struct bio *bio) {
  switch (bio_op(bio)) {
  case REQ_OP_READ:
  case REQ_OP_WRITE:
    return true;
  default:
    return false;
  }
}

static sector_t custom_map_sector(struct dm_target *ti, sector_t bi_sector) {
  struct custom_c *cc = ti->private;

  return cc->start + dm_target_offset(ti, bi_sector);
}

static struct active_io *active_io_create(struct custom_c *cc,
                                          struct bio *bio) {
  struct active_io *io;
  sector_t nr_sectors = bio_sectors(bio);

  if (!nr_sectors)
    return NULL;

  io = kzalloc(sizeof(*io), GFP_NOIO);
  if (!io)
    return NULL;

  io->start = bio->bi_iter.bi_sector;
  io->last = io->start + nr_sectors - 1;
  io->subtree_last = io->last;
  io->is_write = bio_op(bio) == REQ_OP_WRITE;
  io->id = atomic64_inc_return(&cc->next_io_id);

  return io;
}

static void check_conflicts(struct custom_c *cc, struct active_io *new_io) {
  struct active_io *cur;

  cur = active_io_tree_iter_first(&cc->active_ios, new_io->start, new_io->last);
  while (cur) {
    if (new_io->is_write || cur->is_write) {
      pr_warn(
          "%s: race: new #%llu %s [%llu,%llu] conflicts with active #%llu %s "
          "[%llu,%llu]\n",
          MODULE_NAME, (unsigned long long)new_io->id,
          new_io->is_write ? "write" : "read",
          (unsigned long long)new_io->start, (unsigned long long)new_io->last,
          (unsigned long long)cur->id, cur->is_write ? "write" : "read",
          (unsigned long long)cur->start, (unsigned long long)cur->last);
    }

    cur = active_io_tree_iter_next(cur, new_io->start, new_io->last);
  }
}

static void active_io_track(struct custom_c *cc, struct active_io *io) {
  unsigned long flags;

  spin_lock_irqsave(&cc->lock, flags);
  check_conflicts(cc, io);
  active_io_tree_insert(io, &cc->active_ios);
  spin_unlock_irqrestore(&cc->lock, flags);
}

static void active_io_untrack(struct custom_c *cc, struct active_io *io) {
  unsigned long flags;

  if (!io)
    return;

  spin_lock_irqsave(&cc->lock, flags);
  active_io_tree_remove(io, &cc->active_ios);
  spin_unlock_irqrestore(&cc->lock, flags);

  kfree(io);
}

static int custom_ctr(struct dm_target *ti, unsigned int argc, char **argv) {
  struct custom_c *cc;
  int ret;

  if (argc != 1) {
    ti->error = "Invalid argument count";
    return -EINVAL;
  }

  cc = kzalloc(sizeof(*cc), GFP_KERNEL);
  if (!cc) {
    ti->error = "Cannot allocate custom context";
    return -ENOMEM;
  }

  cc->start = 0;
  spin_lock_init(&cc->lock);
  cc->active_ios = RB_ROOT_CACHED;
  atomic64_set(&cc->next_io_id, 0);

  ret = dm_get_device(ti, argv[0], dm_table_get_mode(ti->table), &cc->dev);
  if (ret) {
    ti->error = "Device lookup failed";
    goto bad;
  }

  ti->num_flush_bios = 1;
  ti->num_discard_bios = 1;
  ti->num_secure_erase_bios = 1;
  ti->num_write_zeroes_bios = 1;
  ti->per_io_data_size = sizeof(struct custom_io);
  ti->flush_bypasses_map = true;
  ti->private = cc;

  return 0;

bad:
  kfree(cc);
  return ret;
}

static void custom_dtr(struct dm_target *ti) {
  struct custom_c *cc = ti->private;

  WARN_ON_ONCE(!RB_EMPTY_ROOT(&cc->active_ios.rb_root));
  dm_put_device(ti, cc->dev);
  kfree(cc);
}

static int custom_map(struct dm_target *ti, struct bio *bio) {
  struct custom_c *cc = ti->private;
  struct custom_io *cio = dm_per_bio_data(bio, sizeof(*cio));
  struct active_io *io;

  cio->cc = cc;
  cio->active = NULL;

  if (!bio_sectors(bio))
    goto remap;

  if (!is_read_or_write(bio))
    goto remap;

  io = active_io_create(cc, bio);
  if (!io)
    return DM_MAPIO_KILL;

  cio->active = io;
  active_io_track(cc, io);

remap:
  bio_set_dev(bio, cc->dev->bdev);
  bio->bi_iter.bi_sector = custom_map_sector(ti, bio->bi_iter.bi_sector);

  return DM_MAPIO_REMAPPED;
}

static int custom_end_io(struct dm_target *ti, struct bio *bio,
                         blk_status_t *error) {
  struct custom_io *cio = dm_per_bio_data(bio, sizeof(*cio));

  active_io_untrack(cio->cc, cio->active);
  cio->active = NULL;

  return DM_ENDIO_DONE;
}

static void custom_status(struct dm_target *ti, status_type_t type,
                          unsigned int status_flags, char *result,
                          unsigned int maxlen) {
  struct custom_c *cc = ti->private;
  size_t sz = 0;

  switch (type) {
  case STATUSTYPE_INFO:
    result[0] = '\0';
    break;
  case STATUSTYPE_TABLE:
    DMEMIT("%s", cc->dev->name);
    break;
  case STATUSTYPE_IMA:
    DMEMIT("target_name=%s,target_version=%u.%u.%u,device_name=%s;",
           ti->type->name, ti->type->version[0], ti->type->version[1],
           ti->type->version[2], cc->dev->name);
    break;
  }
}

static int custom_iterate_devices(struct dm_target *ti,
                                  iterate_devices_callout_fn fn, void *data) {
  struct custom_c *cc = ti->private;

  return fn(ti, cc->dev, cc->start, ti->len, data);
}

static struct target_type custom_target = {
    .name = MODULE_NAME,
    .version = {1, 0, 0},
    .features = DM_TARGET_PASSES_INTEGRITY,
    .module = THIS_MODULE,
    .ctr = custom_ctr,
    .dtr = custom_dtr,
    .map = custom_map,
    .end_io = custom_end_io,
    .status = custom_status,
    .iterate_devices = custom_iterate_devices,
};

static int __init dm_custom_init(void) {
  int ret = dm_register_target(&custom_target);

  if (ret < 0)
    pr_err("%s: register failed %d\n", MODULE_NAME, ret);
  else
    pr_info("%s: Module loaded\n", MODULE_NAME);

  return ret;
}

static void __exit dm_custom_exit(void) {
  dm_unregister_target(&custom_target);
  pr_info("%s: Module unloaded\n", MODULE_NAME);
}

module_init(dm_custom_init);
module_exit(dm_custom_exit);