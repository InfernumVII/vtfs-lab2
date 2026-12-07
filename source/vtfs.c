#include <linux/fs.h>
#include <linux/init.h>
#include <linux/list.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/printk.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#define MODULE_NAME "vtfs"
#define VTFS_ROOT_INO 100
#define VTFS_NAME_LEN 256
#define VTFS_MAX_FILE_SIZE (1024 * 1024)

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

struct vtfs_data {
  ino_t ino;
  char* content;
  size_t size;
  size_t capacity;
  struct list_head list;
};

static LIST_HEAD(vtfs_files);
static LIST_HEAD(vtfs_datas);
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
int vtfs_setattr(struct user_namespace* ns, struct dentry* dentry, struct iattr* attr);
int vtfs_link(struct dentry* old_dentry, struct inode* parent_dir, struct dentry* new_dentry);

static struct vtfs_file* vtfs_find_entry(ino_t parent_ino, const char* name) {
  struct vtfs_file* f;
  list_for_each_entry(f, &vtfs_files, list) {
    if (f->parent_ino == parent_ino && !strcmp(f->name, name)) {
      return f;
    }
  }
  return NULL;
}

static struct vtfs_data* vtfs_find_data(ino_t ino) {
  struct vtfs_data* d;
  list_for_each_entry(d, &vtfs_datas, list) {
    if (d->ino == ino) {
      return d;
    }
  }
  return NULL;
}

static void vtfs_free_data_if_unused(ino_t ino) {
  struct vtfs_file* f;
  struct vtfs_data* d;

  list_for_each_entry(f, &vtfs_files, list) {
    if (f->ino == ino) {
      return;
    }
  }
  d = vtfs_find_data(ino);
  if (d != NULL) {
    list_del(&d->list);
    kfree(d->content);
    kfree(d);
  }
}

static int vtfs_grow_content(struct vtfs_data* d, size_t need) {
  size_t new_capacity;
  char* new_content;

  if (need <= d->capacity) {
    return 0;
  }
  new_capacity = max(need, d->capacity * 2);
  if (new_capacity > VTFS_MAX_FILE_SIZE) {
    new_capacity = VTFS_MAX_FILE_SIZE;
  }
  new_content = krealloc(d->content, new_capacity, GFP_KERNEL);
  if (new_content == NULL) {
    return -ENOMEM; /* Out of memory */
  }
  d->content = new_content;
  d->capacity = new_capacity;
  return 0;
}

static struct vtfs_data* vtfs_prepare_data(ino_t ino, size_t need) {
  struct vtfs_data* d = vtfs_find_data(ino);

  if (d == NULL) {
    d = kzalloc(sizeof(*d), GFP_KERNEL);
    if (d == NULL) {
      return NULL;
    }
    d->ino = ino;
    list_add_tail(&d->list, &vtfs_datas);
  }
  if (vtfs_grow_content(d, need)) {
    return NULL;
  }
  return d;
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

size_t vtfs_storage_size(ino_t ino) {
  struct vtfs_data* d;
  size_t size = 0;

  mutex_lock(&vtfs_lock);
  d = vtfs_find_data(ino);
  if (d != NULL) {
    size = d->size;
  }
  mutex_unlock(&vtfs_lock);
  return size;
}

ssize_t vtfs_storage_read(ino_t ino, char __user* buffer, size_t len, loff_t pos) {
  struct vtfs_data* d;
  size_t n;
  ssize_t ret = 0;

  if (pos < 0) {
    return -EINVAL; /* Invalid argument */
  }

  mutex_lock(&vtfs_lock);
  d = vtfs_find_data(ino);
  if (d != NULL && pos < d->size) {
    n = min(len, d->size - (size_t)pos);
    if (copy_to_user(buffer, d->content + pos, n)) {
      ret = -EFAULT; /* Bad address */
    } else {
      ret = n;
    }
  }
  mutex_unlock(&vtfs_lock);
  return ret;
}


static ssize_t vtfs_write_data(
    ino_t ino, const char __user* buffer, size_t len, loff_t pos, size_t* new_size
) {
  struct vtfs_data* d;
  size_t end = pos + len;

  d = vtfs_prepare_data(ino, end);
  if (d == NULL) {
    return -ENOMEM; /* Out of memory */
  }
  if (pos > d->size) {
    //Заполняем нулями пробел
    memset(d->content + d->size, 0, pos - d->size);
  }
  if (copy_from_user(d->content + pos, buffer, len)) {
    return -EFAULT; /* Bad address */
  }
  if (end > d->size) {
    d->size = end;
  }
  *new_size = d->size;
  return len;
}

ssize_t vtfs_storage_write(
    ino_t ino, const char __user* buffer, size_t len, loff_t pos, size_t* new_size
) {
  ssize_t ret;

  if (pos < 0) {
    return -EINVAL; /* Invalid argument */
  }
  if (pos >= VTFS_MAX_FILE_SIZE || len > VTFS_MAX_FILE_SIZE - pos) {
    return -EFBIG; /* File too large */
  }

  mutex_lock(&vtfs_lock);
  ret = vtfs_write_data(ino, buffer, len, pos, new_size);
  mutex_unlock(&vtfs_lock);
  return ret;
}

static int vtfs_truncate_data(ino_t ino, loff_t size) {
  struct vtfs_data* d;

  if (size == 0 && vtfs_find_data(ino) == NULL) {
    return 0;
  }
  d = vtfs_prepare_data(ino, size);
  if (d == NULL) {
    return -ENOMEM; /* Out of memory */
  }
  if (size > d->size) {
    memset(d->content + d->size, 0, size - d->size);
  }
  d->size = size;
  return 0;
}

int vtfs_storage_truncate(ino_t ino, loff_t size) {
  int err;

  if (size < 0) {
    return -EINVAL; /* Invalid argument */
  }
  if (size > VTFS_MAX_FILE_SIZE) {
    return -EFBIG; /* File too large */
  }

  mutex_lock(&vtfs_lock);
  err = vtfs_truncate_data(ino, size);
  mutex_unlock(&vtfs_lock);
  return err;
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

unsigned int vtfs_storage_nlink(ino_t ino) {
  struct vtfs_file* f;
  unsigned int n = 0;

  mutex_lock(&vtfs_lock);
  list_for_each_entry(f, &vtfs_files, list) {
    if (f->ino == ino) {
      n++;
    }
  }
  mutex_unlock(&vtfs_lock);
  return n;
}

int vtfs_storage_link(ino_t parent_ino, const char* name, ino_t ino, umode_t mode) {
  int err;

  mutex_lock(&vtfs_lock);
  err = vtfs_insert_entry(parent_ino, name, mode, ino);
  mutex_unlock(&vtfs_lock);
  return err;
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
  ino_t ino;
  int err = -ENOENT; /* No such file or directory */

  mutex_lock(&vtfs_lock);
  f = vtfs_find_entry(parent_ino, name);
  if (f != NULL) {
    ino = f->ino;
    list_del(&f->list);
    kfree(f);
    vtfs_free_data_if_unused(ino);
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
  struct vtfs_data* d;
  struct vtfs_data* dtmp;

  mutex_lock(&vtfs_lock);
  list_for_each_entry_safe(f, tmp, &vtfs_files, list) {
    list_del(&f->list);
    kfree(f);
  }
  list_for_each_entry_safe(d, dtmp, &vtfs_datas, list) {
    list_del(&d->list);
    kfree(d->content);
    kfree(d);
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
    .fsync = noop_fsync,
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
    .link = vtfs_link,
};

ssize_t vtfs_read(struct file* filp, char __user* buffer, size_t len, loff_t* offset) {
  ino_t ino = file_inode(filp)->i_ino;
  ssize_t ret = vtfs_storage_read(ino, buffer, len, *offset);

  if (ret > 0) {
    *offset += ret;
  }
  return ret;
}

ssize_t vtfs_write(struct file* filp, const char __user* buffer, size_t len, loff_t* offset) {
  struct inode* inode = file_inode(filp);
  loff_t pos = *offset;
  size_t new_size;
  ssize_t ret;

  if (filp->f_flags & O_APPEND) {
    pos = vtfs_storage_size(inode->i_ino);
  }

  ret = vtfs_storage_write(inode->i_ino, buffer, len, pos, &new_size);
  if (ret > 0) {
    *offset = pos + ret;
    i_size_write(inode, new_size);
    inode->i_mtime = inode->i_ctime = current_time(inode);
  }
  return ret;
}

int vtfs_setattr(struct user_namespace* ns, struct dentry* dentry, struct iattr* attr) {
  struct inode* inode = d_inode(dentry);
  int err;

  err = setattr_prepare(ns, dentry, attr);
  if (err) {
    return err;
  }

  if (attr->ia_valid & ATTR_SIZE) {
    err = vtfs_storage_truncate(inode->i_ino, attr->ia_size);
    if (err) {
      return err;
    }
    i_size_write(inode, attr->ia_size);
  }

  setattr_copy(ns, inode, attr);
  return 0;
}

struct file_operations vtfs_file_ops = {
    .owner = THIS_MODULE,
    .read = vtfs_read,
    .write = vtfs_write,
    .llseek = generic_file_llseek,
    .fsync = noop_fsync,
};

struct inode_operations vtfs_file_inode_ops = {
    .setattr = vtfs_setattr,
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
  struct inode* inode = d_inode(child_dentry);
  int err;

  LOG("[%s] - child_dentry[%s] - root-i[%lu]\n", "vtfs_unlink", name, root);
  err = vtfs_storage_remove(root, name);
  if (err) {
    return err;
  }
  inode->i_ctime = current_time(inode);
  drop_nlink(inode);
  return 0;
}

int vtfs_link(struct dentry* old_dentry, struct inode* parent_dir, struct dentry* new_dentry) {
  struct inode* inode = d_inode(old_dentry);
  const char* name = new_dentry->d_name.name;
  int err;

  LOG("[%s] - ino[%lu] - new[%s] - root-i[%lu]\n",
      "vtfs_link",
      inode->i_ino,
      name,
      parent_dir->i_ino);
  err = vtfs_storage_link(parent_dir->i_ino, name, inode->i_ino, inode->i_mode);
  if (err) {
    return err;
  }
  inode->i_ctime = current_time(inode);
  inc_nlink(inode);
  ihold(inode);
  d_instantiate(new_dentry, inode);
  return 0;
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
  int err;

  LOG("[%s] - child_dentry[%s] - root-i[%lu]\n", "vtfs_rmdir", name, root);
  err = vtfs_storage_remove_dir(root, name);
  if (err) {
    return err;
  }
  clear_nlink(d_inode(child_dentry));
  return 0;
}

struct inode* vtfs_get_inode(
    struct super_block* sb, const struct inode* dir, umode_t mode, ino_t i_ino
) {
  struct inode* inode = iget_locked(sb, i_ino);
  if (inode == NULL) {
    return NULL;
  }
  if (!(inode->i_state & I_NEW)) {
    return inode;
  }
  inode_init_owner(&init_user_ns, inode, dir, mode);
  inode->i_ino = i_ino;
  inode->i_atime = inode->i_mtime = inode->i_ctime = current_time(inode);

  if (S_ISDIR(mode)) {
    inode->i_op = &vtfs_inode_ops;
    inode->i_fop = &vtfs_dir_ops;
  } else if (S_ISREG(mode)) {
    inode->i_op = &vtfs_file_inode_ops;
    inode->i_fop = &vtfs_file_ops;
    i_size_write(inode, vtfs_storage_size(i_ino));
    set_nlink(inode, vtfs_storage_nlink(i_ino));
  }
  unlock_new_inode(inode);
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