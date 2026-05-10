#include <linux/module.h>
#include <linux/printk.h>
#include <linux/time.h>

#define MODULE_NAME "io_detector"

MODULE_LICENSE("GPL");
MODULE_AUTHOR("TheIrishMan05");
MODULE_DESCRIPTION("YADRO TRAID test-case: i/o race-condition detector");

static int __init io_detector_init(void) {
  printk(KERN_INFO "%s: Module loaded\n", MODULE_NAME);
  return 0;
}

static void __exit io_detector_exit(void) {
  printk(KERN_INFO "%s: Module unloaded\n", MODULE_NAME);
}

module_init(io_detector_init);
module_exit(io_detector_exit);