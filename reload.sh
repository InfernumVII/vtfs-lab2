#!/bin/bash
set -e
make
sudo umount /mnt/vt 2>/dev/null || true
sudo rmmod vtfs 2>/dev/null || true
sudo insmod source/vtfs.ko
sudo mount -t vtfs "TODO" /mnt/vt