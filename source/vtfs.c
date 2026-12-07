#include <linux/fs.h>
#include <linux/init.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/printk.h>
#include <linux/slab.h>

#define MODULE_NAME "vtfs"
#define VTFS_ROOT_INO 100
#define VTFS_NAME_LEN 256

MODULE_LICENSE("GPL");
MODULE_AUTHOR("infernumvii");
MODULE_DESCRIPTION("A simple FS kernel module");

#define LOG(fmt, ...) pr_info("[" MODULE_NAME "]: " fmt, ##__VA_ARGS__)
//https://elixir.bootlin.com/linux/v5.15/source/fs/inode.c#L425
struct vtfs_file {
  char name[VTFS_NAME_LEN];
  ino_t ino;
  ino_t parent_ino;
  umode_t mode;
  struct list_head list;
};

static LIST_HEAD(vtfs_files);
static DEFINE_MUTEX(vtfs_lock);
static ino_t next_ino = 101;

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
int vtfs_mkdir(
    struct user_namespace* ns, struct inode* parent_inode, struct dentry* child_dentry, umode_t mode
);
int vtfs_rmdir(struct inode* parent_inode, struct dentry* child_dentry);

static struct vtfs_file* vtfs_find_entry(ino_t parent_ino, const char* name) {
  struct vtfs_file* f;
  list_for_each_entry(f, &vtfs_files, list) {
    if (f->parent_ino == parent_ino && !strcmp(f->name, name)) {
      return f;
    }
  }
  return NULL;
}

static int vtfs_insert_entry(ino_t parent_ino, const char* name, umode_t mode, ino_t ino) {
  struct vtfs_file* f;

  if (strlen(name) >= VTFS_NAME_LEN) {
    return -ENAMETOOLONG; /* File name too long */
  }
  if (vtfs_find_entry(parent_ino, name) != NULL) {
    return -EEXIST; /* File exists */
  }
  f = kmalloc(sizeof(*f), GFP_KERNEL);
  if (f == NULL) {
    return -ENOMEM; /* Out of memory */
  }
  strscpy(f->name, name, VTFS_NAME_LEN);
  f->parent_ino = parent_ino;
  f->mode = mode;
  f->ino = ino;
  list_add_tail(&f->list, &vtfs_files);
  return 0;
}

int vtfs_storage_find(ino_t parent_ino, const char* name, ino_t* ino, umode_t* mode) {
  struct vtfs_file* f;
  int found = 0;

  mutex_lock(&vtfs_lock);
  f = vtfs_find_entry(parent_ino, name);
  if (f != NULL) {
    *ino = f->ino;
    *mode = f->mode;
    found = 1;
  }
  mutex_unlock(&vtfs_lock);
  return found;
}

int vtfs_storage_add(ino_t parent_ino, const char* name, umode_t mode, ino_t* ino) {
  int err;

  mutex_lock(&vtfs_lock);
  err = vtfs_insert_entry(parent_ino, name, mode, next_ino);
  if (err == 0) {
    *ino = next_ino++;
  }
  mutex_unlock(&vtfs_lock);
  return err;
}

int vtfs_storage_remove(ino_t parent_ino, const char* name) {
  struct vtfs_file* f;
  int err = -ENOENT; /* No such file or directory */

  mutex_lock(&vtfs_lock);
  f = vtfs_find_entry(parent_ino, name);
  if (f != NULL) {
    list_del(&f->list);
    kfree(f);
    err = 0;
  }
  mutex_unlock(&vtfs_lock);
  return err;
}

int vtfs_storage_remove_dir(ino_t parent_ino, const char* name) {
  struct vtfs_file* f;
  struct vtfs_file* child;
  int err = -ENOENT; /* No such file or directory */

  mutex_lock(&vtfs_lock);
  f = vtfs_find_entry(parent_ino, name);
  if (f != NULL) {
    err = 0;
    list_for_each_entry(child, &vtfs_files, list) {
      if (child->parent_ino == f->ino) {
        err = -ENOTEMPTY; /* Directory not empty */
        break;
      }
    }
    if (err == 0) {
      list_del(&f->list);
      kfree(f);
    }
  }
  mutex_unlock(&vtfs_lock);
  return err;
}

int vtfs_storage_nth(ino_t parent_ino, unsigned long n, char* name, ino_t* ino, umode_t* mode) {
  struct vtfs_file* f;
  unsigned long i = 0;
  int found = 0;

  mutex_lock(&vtfs_lock);
  list_for_each_entry(f, &vtfs_files, list) {
    if (f->parent_ino != parent_ino) {
      continue;
    }
    if (i == n) {
      strscpy(name, f->name, VTFS_NAME_LEN);
      *ino = f->ino;
      *mode = f->mode;
      found = 1;
      break;
    }
    i++;
  }
  mutex_unlock(&vtfs_lock);
  return found;
}

void vtfs_storage_clear(void) {
  struct vtfs_file* f;
  struct vtfs_file* tmp;

  mutex_lock(&vtfs_lock);
  list_for_each_entry_safe(f, tmp, &vtfs_files, list) {
    list_del(&f->list);
    kfree(f);
  }
  mutex_unlock(&vtfs_lock);
}

int vtfs_iterate(struct file* filp, struct dir_context* ctx) {
  ino_t dir_ino = file_inode(filp)->i_ino;
  char name[VTFS_NAME_LEN];
  ino_t ino;
  umode_t mode;
  unsigned char type;

  LOG("[%s] - ino[%lu] - pos[%lld]\n", "vtfs_iterate", dir_ino, ctx->pos);

  if (!dir_emit_dots(filp, ctx)) {
    return 0;
  }

  while (vtfs_storage_nth(dir_ino, ctx->pos - 2, name, &ino, &mode)) {
    type = S_ISDIR(mode) ? DT_DIR : DT_REG;

    if (!dir_emit(ctx, name, strlen(name), ino, type)) {
      return 0;
    }
    ctx->pos++;
  }
  return 0;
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
  ino_t ino;
  umode_t mode;

  LOG("[%s] - child_dentry[%s] - root-i[%lu]\n", "vtfs_lookup", name, root);
  if (vtfs_storage_find(root, name, &ino, &mode)) {
    struct inode* inode = vtfs_get_inode(parent_inode->i_sb, NULL, mode, ino);
    if (inode != NULL) {
      d_add(child_dentry, inode);
    }
  }
  return NULL;
}

struct inode_operations vtfs_inode_ops = {
    .lookup = vtfs_lookup,
    .create = vtfs_create,
    .unlink = vtfs_unlink,
    .mkdir = vtfs_mkdir,
    .rmdir = vtfs_rmdir,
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
  struct inode* inode;
  ino_t ino;
  int err;

  LOG("[%s] - child_dentry[%s] - root-i[%lu]\n", "vtfs_create", name, root);
  err = vtfs_storage_add(root, name, S_IFREG | S_IRWXUGO, &ino);
  if (err) {
    return err;
  }

  inode = vtfs_get_inode(parent_inode->i_sb, NULL, S_IFREG | S_IRWXUGO, ino);
  if (inode == NULL) {
    vtfs_storage_remove(root, name);
    return -ENOMEM; /* Out of memory */
  }

  d_add(child_dentry, inode);
  return 0;
}

int vtfs_unlink(struct inode* parent_inode, struct dentry* child_dentry) {
  const char* name = child_dentry->d_name.name;
  ino_t root = parent_inode->i_ino;

  LOG("[%s] - child_dentry[%s] - root-i[%lu]\n", "vtfs_unlink", name, root);
  return vtfs_storage_remove(root, name);
}

int vtfs_mkdir(
    struct user_namespace* ns, struct inode* parent_inode, struct dentry* child_dentry, umode_t mode
) {
  ino_t root = parent_inode->i_ino;
  const char* name = child_dentry->d_name.name;
  struct inode* inode;
  ino_t ino;
  int err;

  LOG("[%s] - child_dentry[%s] - root-i[%lu]\n", "vtfs_mkdir", name, root);
  err = vtfs_storage_add(root, name, S_IFDIR | S_IRWXUGO, &ino);
  if (err) {
    return err;
  }

  inode = vtfs_get_inode(parent_inode->i_sb, NULL, S_IFDIR | S_IRWXUGO, ino);
  if (inode == NULL) {
    vtfs_storage_remove(root, name);
    return -ENOMEM; /* Out of memory */
  }

  d_add(child_dentry, inode);
  return 0;
}

int vtfs_rmdir(struct inode* parent_inode, struct dentry* child_dentry) {
  const char* name = child_dentry->d_name.name;
  ino_t root = parent_inode->i_ino;

  LOG("[%s] - child_dentry[%s] - root-i[%lu]\n", "vtfs_rmdir", name, root);
  return vtfs_storage_remove_dir(root, name);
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
  vtfs_storage_clear();
  LOG("VTFS left the kernel\n");
}

module_init(vtfs_init);
module_exit(vtfs_exit);