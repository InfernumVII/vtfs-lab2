#include <linux/fs.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/printk.h>

#define MODULE_NAME "vtfs"
#define VTFS_ROOT_INO 100

MODULE_LICENSE("GPL");
MODULE_AUTHOR("infernumvii");
MODULE_DESCRIPTION("A simple FS kernel module");

#define LOG(fmt, ...) pr_info("[" MODULE_NAME "]: " fmt, ##__VA_ARGS__)
//https://elixir.bootlin.com/linux/v5.15/source/fs/inode.c#L425

int mask = 0;

struct inode* vtfs_get_inode(
    struct super_block* sb, const struct inode* dir, umode_t mode, ino_t i_ino
);
int vtfs_create(
    struct user_namespace* ns,
    struct inode* parent_inode,
    struct dentry* child_dentry,
    umode_t mode,
    bool b
);
int vtfs_unlink(struct inode* parent_inode, struct dentry* child_dentry);

int vtfs_iterate(struct file* filp, struct dir_context* ctx) {
  char fsname[16];
  struct dentry* dentry = filp->f_path.dentry;
  struct inode* inode = dentry->d_inode;
  unsigned long offset = ctx->pos;
  ino_t ino = inode->i_ino;

  unsigned char ftype;
  ino_t dino;
  bool show;
  while (true) {
    show = true;
    if (ino == 100) {
      if (offset == 0) {
        strcpy(fsname, ".");
        ftype = DT_DIR;
        dino = ino;
      } else if (offset == 1) {
        strcpy(fsname, "..");
        ftype = DT_DIR;
        dino = dentry->d_parent->d_inode->i_ino;
      } else if (offset == 2) {
        strcpy(fsname, "test.txt");
        ftype = DT_REG;
        dino = 101;
        show = mask & 1;
      } else if (offset == 3) {
        strcpy(fsname, "new_file.txt");
        ftype = DT_REG;
        dino = 102;
        show = mask & 2;
      } else {
        return 0;
      }
    } else {
      return 0;
    }

    if (show && !dir_emit(ctx, fsname, strlen(fsname), dino, ftype)) {
      return 0;
    }

    offset++;
    ctx->pos++;
  }
}

struct file_operations vtfs_dir_ops = {
    .owner = THIS_MODULE,
    .iterate = vtfs_iterate,
};

struct dentry* vtfs_lookup(
    struct inode* parent_inode, struct dentry* child_dentry, unsigned int flag
) {
  ino_t root = parent_inode->i_ino;
  const char* name = child_dentry->d_name.name;
  if (root == 100 && !strcmp(name, "test.txt") && (mask & 1)) {
    struct inode* inode = vtfs_get_inode(parent_inode->i_sb, NULL, S_IFREG | 0777, 101);
    d_add(child_dentry, inode);
  } else if (root == 100 && !strcmp(name, "new_file.txt") && (mask & 2)) {
    struct inode* inode = vtfs_get_inode(parent_inode->i_sb, NULL, S_IFREG | 0777, 102);
    d_add(child_dentry, inode);
  } else if (root == 100 && !strcmp(name, "dir")) {
    struct inode* inode = vtfs_get_inode(parent_inode->i_sb, NULL, S_IFDIR | 0777, 200);
    d_add(child_dentry, inode);
  }
  return NULL;
}

struct inode_operations vtfs_inode_ops = {
    .lookup = vtfs_lookup,
    .create = vtfs_create,
    .unlink = vtfs_unlink,
};

struct file_operations vtfs_file_ops = {
    .owner = THIS_MODULE,
};

int vtfs_create(
    struct user_namespace* ns,
    struct inode* parent_inode,
    struct dentry* child_dentry,
    umode_t mode,
    bool b
) {
  ino_t root = parent_inode->i_ino;
  const char* name = child_dentry->d_name.name;
  if (root == 100 && !strcmp(name, "test.txt")) {
    struct inode* inode = vtfs_get_inode(parent_inode->i_sb, NULL, S_IFREG | S_IRWXUGO, 101);
    inode->i_op = &vtfs_inode_ops;
    inode->i_fop = &vtfs_file_ops;

    d_add(child_dentry, inode);
    mask |= 1;
  } else if (root == 100 && !strcmp(name, "new_file.txt")) {
    struct inode* inode = vtfs_get_inode(parent_inode->i_sb, NULL, S_IFREG | S_IRWXUGO, 102);
    inode->i_op = &vtfs_inode_ops;
    inode->i_fop = &vtfs_file_ops;

    d_add(child_dentry, inode);
    mask |= 2;
  }
  return 0;
}

int vtfs_unlink(struct inode* parent_inode, struct dentry* child_dentry) {
  const char* name = child_dentry->d_name.name;
  ino_t root = parent_inode->i_ino;
  if (root == 100 && !strcmp(name, "test.txt")) {
    mask &= ~1;
  } else if (root == 100 && !strcmp(name, "new_file.txt")) {
    mask &= ~2;
  }
  return 0;
}

struct inode* vtfs_get_inode(
    struct super_block* sb, const struct inode* dir, umode_t mode, ino_t i_ino
) {
  struct inode* inode = new_inode(sb);
  if (inode == NULL) {
    return NULL;
  }
  inode_init_owner(&init_user_ns, inode, dir, mode);
  inode->i_ino = i_ino;
  inode->i_atime = inode->i_mtime = inode->i_ctime = current_time(inode);

  if (S_ISDIR(mode)) {
    inode->i_op = &vtfs_inode_ops;
    inode->i_fop = &vtfs_dir_ops;
  } else if (S_ISREG(mode)) {
    inode->i_fop = &vtfs_file_ops;
  }
  return inode;
}

int vtfs_fill_super(struct super_block* sb, void* data, int silent) {
  struct inode* inode = vtfs_get_inode(sb, NULL, S_IFDIR | 0777, VTFS_ROOT_INO);
  if (inode == NULL) {
    return -ENOMEM; /* Out of memory */
  }

  sb->s_root = d_make_root(inode);
  if (sb->s_root == NULL) {
    return -ENOMEM; /* Out of memory */
  }

  LOG("superblock filled\n");
  return 0;
}

struct dentry* vtfs_mount(
    struct file_system_type* fs_type, int flags, const char* token, void* data
) {
  struct dentry* ret = mount_nodev(fs_type, flags, data, vtfs_fill_super);
  if (IS_ERR(ret)) {
    LOG("can't mount file system\n");
  } else {
    LOG("mounted successfully (token: %s)\n", token);
  }
  return ret;
}

void vtfs_kill_sb(struct super_block* sb) {
  kill_anon_super(sb);
  LOG("super block is destroyed, unmounted successfully\n");
}

struct file_system_type vtfs_fs_type = {
    .owner = THIS_MODULE,
    .name = "vtfs",
    .mount = vtfs_mount,
    .kill_sb = vtfs_kill_sb,
};

static int __init vtfs_init(void) {
  int err = register_filesystem(&vtfs_fs_type);
  if (err) {
    LOG("register_filesystem failed: %d\n", err);
    return err;
  }
  LOG("VTFS joined the kernel\n");
  return 0;
}

static void __exit vtfs_exit(void) {
  unregister_filesystem(&vtfs_fs_type);
  LOG("VTFS left the kernel\n");
}

module_init(vtfs_init);
module_exit(vtfs_exit);