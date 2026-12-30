/* The caller holds the verified Data root. Both lookups hold an iocount,
 * even when APFS resolves the two names to the same directory. */
static int
native_owner_link_one(vfs_context_t ctx, mount_t data_mount, const char *path,
    const char *destination, int *existing)
{
	extern volatile int native_owner_root_accepted;
	extern volatile dev_t native_owner_root_mount_device;
	vnode_t src = NULLVP, dst = NULLVP, check = NULLVP;
	const char *stage = "lookup-source";
	int src_type = -1, dst_type = -1, src_data = -1, dst_data = -1, same = -1;
	int err = vnode_lookup(path, VNODE_LOOKUP_NOFOLLOW, &src, ctx);
	if (err) goto out;
	src_type = (int)vnode_vtype(src);
	mount_t sm = vnode_mount(src);
	src_data = sm == data_mount;

	stage = "lookup-target";
	err = vnode_lookup(destination, VNODE_LOOKUP_NOFOLLOW, &dst, ctx);
	if (err) goto out;
	dst_type = (int)vnode_vtype(dst);
	dst_data = vnode_mount(dst) == data_mount;
	same = src == dst;
	if (src_type != VDIR || dst_type != VDIR) {
		stage = src_type != VDIR ? "source-type" : "target-type";
		err = ENOTDIR;
	} else if (!dst_data) {
		stage = "target-volume";
		err = EXDEV;
	} else if (same) {
		stage = "existing";
		(*existing)++;
	} else if (src_data) {
		/* Same mount alone does not prove that this is the intended directory. */
		stage = "wrong-directory";
		err = EINVAL;
	} else {
		/* SystemOS can cover /. Use the verified OS device, not rootvnode. */
		vnode_t dev = sm ? vfs_devvp(sm) : NULLVP;
		int os_source = dev && native_owner_root_accepted &&
		    native_owner_root_mount_device != NODEV && (vfs_flags(sm) & MNT_RDONLY) &&
		    vnode_specrdev(dev) == native_owner_root_mount_device;
		if (dev) vnode_put(dev);
		if (!os_source) {
			stage = "source-volume";
			err = EXDEV;
			goto out;
		}
		stage = "set";
		err = vnode_setasfirmlink(src, dst);
		if (err) goto out;
		stage = "lookup-after-set";
		err = vnode_lookup(path, VNODE_LOOKUP_NOFOLLOW, &check, ctx);
		if (err) goto out;
		if (check != dst) {
			stage = "wrong-after-set";
			err = EINVAL;
		} else {
			stage = "created";
		}
	}
out:
	printf("Pair91 link path=%s stage=%s err=%d srcType=%d dstType=%d srcData=%d dstData=%d same=%d\n",
	    path, stage, err, src_type, dst_type, src_data, dst_data, same);
	if (check) vnode_put(check);
	if (dst) vnode_put(dst);
	if (src) vnode_put(src);
	return err;
}
