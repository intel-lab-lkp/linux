.. SPDX-License-Identifier: GPL-2.0

.. include:: ../../disclaimer-zh_CN.rst

:翻译:

 傅炜 Fu Wei <tekkamanninja@gmail.com>

:校译:

 傅炜 Fu Wei <tekkamanninja@gmail.com>

V4L2 文件句柄
--------------

``v4l2_fh`` 结构体用于保存 V4L2 框架使用的文件句柄专属数据。
所有驱动都必须使用它。

驱动在 ``open()`` 文件操作中分配 ``v4l2_fh``，通常将其嵌入到
更大的驱动专用结构体中。必须调用 ``v4l2_fh_init()`` 初始化，
再调用 ``v4l2_fh_add()`` 将其加入视频设备。后者会设置
``file->private_data``，使文件对象关联到该 ``v4l2_fh``。

驱动在 ``release()`` 文件操作中释放 ``v4l2_fh``。释放内存前，
必须依次调用 ``v4l2_fh_del()`` 从视频设备中移除它，并调用
``v4l2_fh_exit()`` 清理。

驱动不应直接访问 ``file->private_data``，而应通过
``file_to_v4l2_fh()`` 获取文件关联的 ``v4l2_fh``。
驱动还可以通过 ``container_of`` 宏取得自己的文件句柄结构体。例如::

    struct my_fh {
        int blah;
        struct v4l2_fh fh;
    };

    ...

    int my_open(struct file *file)
    {
        struct my_fh *my_fh;
        struct video_device *vfd;
        int ret;

        ...

        my_fh = kzalloc_obj(*my_fh);

        ...

        v4l2_fh_init(&my_fh->fh, vfd);

        ...

        v4l2_fh_add(&my_fh->fh, file);
        return 0;
    }

    int my_release(struct file *file)
    {
        struct v4l2_fh *fh = file_to_v4l2_fh(file);
        struct my_fh *my_fh = container_of(fh, struct my_fh, fh);

        ...
        v4l2_fh_del(&my_fh->fh, file);
        v4l2_fh_exit(&my_fh->fh);
        kfree(my_fh);
        return 0;
    }

以下是 v4l2_fh 函数使用的简介：

void v4l2_fh_init(struct v4l2_fh \*fh, struct video_device \*vdev)

  初始化文件句柄。这*必须*在驱动的 v4l2_file_operations->open()
  函数中执行。

void v4l2_fh_add(struct v4l2_fh \*fh, struct file \*filp)

  添加一个 v4l2_fh 到 video_device 文件句柄列表。一旦文件句柄
  初始化完成就必须调用。

void v4l2_fh_del(struct v4l2_fh \*fh, struct file \*filp)

  解除文件句柄与 video_device 的关联。之后才可以调用文件句柄的
  清理函数。

void v4l2_fh_exit(struct v4l2_fh \*fh)

  清理文件句柄。清理完成后，驱动才可以释放 ``v4l2_fh`` 占用的内存。

struct v4l2_fh \*file_to_v4l2_fh(struct file \*filp)

  取得与 ``file`` 对象关联的 ``v4l2_fh`` 实例。


如果 v4l2_fh 不是嵌入在其他结构体中的，则可以用这些辅助函数：

int v4l2_fh_open(struct file \*filp)

  分配一个 v4l2_fh 结构体空间，初始化并将其添加到 file 结构体相关的
  video_device 结构体中。

int v4l2_fh_release(struct file \*filp)

  从 file 结构体相关的 video_device 结构体中删除 v4l2_fh ，清理
  v4l2_fh 并释放空间。

这两个函数可以插入到 v4l2_file_operations 的 open() 和 release()
操作中。


某些驱动需要在第一个文件句柄打开和最后一个文件句柄关闭的时候做些
工作。所以加入了两个辅助函数以检查 v4l2_fh 结构体是否是相关设备
节点打开的唯一文件句柄。

int v4l2_fh_is_singular(struct v4l2_fh \*fh)

  如果此文件句柄是唯一打开的文件句柄，则返回 1 ，否则返回 0 。

int v4l2_fh_is_singular_file(struct file \*filp)

  功能相同，但通过 filp->private_data 调用 v4l2_fh_is_singular。
