.. SPDX-License-Identifier: GPL-2.0

.. include:: ../../disclaimer-zh_CN.rst

:翻译:

 傅炜 Fu Wei <tekkamanninja@gmail.com>

:校译:

 傅炜 Fu Wei <tekkamanninja@gmail.com>

视频设备的内部表示
==================

在 /dev 目录下的实际设备节点根据 video_device 结构体(v4l2-dev.h)
创建。此结构体既可以动态分配也可以嵌入到一个更大的结构体中。

动态分配方法如下::

	struct video_device *vdev = video_device_alloc();

	if (vdev == NULL)
		return -ENOMEM;

	vdev->release = video_device_release;

如果将其嵌入到一个大结构体中，则必须自己实现 release()回调。 ::

	struct video_device *vdev = &my_vdev->vdev;

	vdev->release = my_vdev_release;

release()回调必须被设置，且在最后一个 video_device 用户退出之后
被调用。

默认的 video_device_release()回调只是调用 kfree 来释放之前分配的
内存。

如果 ``video_device`` 嵌入在其他结构体中，而且释放时无须执行操作，
可以使用空实现 ``video_device_release_empty()``。

你应该设置这些域：

- v4l2_dev: 设置为 v4l2_device 父设备。

- name: 设置为唯一的描述性设备名。

- vfl_dir: 采集设备设为 ``VFL_DIR_RX``（值为 0，通常已是默认值）；
  输出设备设为 ``VFL_DIR_TX``；内存到内存的编解码设备设为
  ``VFL_DIR_M2M``。

- fops: 设置为已有的 v4l2_file_operations 结构体。

- ioctl_ops: 如果你使用v4l2_ioctl_ops 来简化 ioctl 的维护
  (强烈建议使用，且将来可能变为强制性的!)，然后设置你自己的
  v4l2_ioctl_ops 结构体。``vfl_type`` 和 ``vfl_dir`` 会用来禁用
  与设备类型或方向不符的操作，例如在非 VBI 节点上禁用 VBI 操作，
  在采集设备上禁用输出操作。这样，VBI 和视频节点就可以共用一份
  ``v4l2_ioctl_ops`` 结构体。

- lock: 如果你要在驱动中实现所有的锁操作，则设为 NULL 。否则
  就要设置一个指向 struct mutex 结构体的指针，这个锁将
  在 unlocked_ioctl 文件操作被调用前由内核获得，并在调用返回后
  释放。详见下一节。

- queue: 指向与该设备节点关联的 ``vb2_queue``。如果 ``queue`` 和
  ``queue->lock`` 都非 ``NULL``，缓冲区队列相关的 ioctl 将使用
  ``queue->lock``，而非上述 ``video_device`` 锁。这些操作包括
  ``VIDIOC_REQBUFS``、``CREATE_BUFS``、``QBUF``、``DQBUF``、
  ``QUERYBUF``、``PREPARE_BUF``、``STREAMON`` 和 ``STREAMOFF``。
  这样 videobuf2 队列无需等待其他 ioctl。辅助函数也通过该队列指针
  检查文件句柄是否有权操作队列。

- prio: 跟踪优先级，用于实现 ``VIDIOC_G_PRIORITY`` 和
  ``VIDIOC_S_PRIORITY``。如果
  设置为 NULL，则会使用 v4l2_device 中的 v4l2_prio_state 结构体。
  如果要对每个设备节点（组）实现独立的优先级，可以将其指向自己
  实现的 v4l2_prio_state 结构体。

- dev_parent: 仅在使用 NULL 作为父设备结构体参数注册 v4l2_device 时
  设置此参数。只有在一个硬件设备包含多个 PCI 设备，共享同一个
  v4l2_device 核心时才会发生。

  cx88 驱动就是一个例子：一个 v4l2_device 结构体核心，被一个裸的
  视频 PCI 设备(cx8800)和一个 MPEG PCI 设备(cx8802)共用。由于
  v4l2_device 无法与特定的 PCI 设备关联，所以没有设置父设备。但当
  video_device 配置后，就知道使用哪个父 PCI 设备了，此时应将
  ``dev_parent`` 设为正确的 PCI 设备。

如果你使用 v4l2_ioctl_ops，则应该在 v4l2_file_operations 结构体中
设置 .unlocked_ioctl 指向 video_ioctl2。

某些情况下你要告诉核心：你在 v4l2_ioctl_ops 指定的某个函数应被忽略。
你可以在 video_register_device 被调用前通过以下函数标记这些 ioctl::

    void v4l2_disable_ioctl(struct video_device *vdev, unsigned int cmd);

基于外部因素（例如某个板卡已被使用），在不创建新结构体的情况下，你想
要关闭 v4l2_ioctl_ops 中某个特性往往需要这个机制。

v4l2_file_operations 结构体是 file_operations 的一个子集。其主要
区别在于：因 inode 参数从未被使用，它将被忽略。

如果需要与媒体框架整合，你必须通过调用 media_entity_pads_init() 初始化
嵌入在 video_device 结构体中的 media_entity（entity 域）结构体::

	struct media_pad *pad = &my_vdev->pad;
	int err;

	err = media_entity_pads_init(&vdev->entity, 1, pad);

pads 数组必须预先初始化。没有必要手动设置 media_entity 的 type 和
name 域。

当视频设备被打开或关闭时，对 entity 的引用将被自动获取或释放。

ioctl 与锁
----------

V4L 核心提供可选的锁服务。``video_device`` 的 ``lock`` 字段指向
一个互斥锁；设置后，``unlocked_ioctl`` 会用它串行化所有 ioctl。

使用 videobuf2 框架时，还可以设置 ``video_device->queue->lock``。
设置后，缓冲区队列 ioctl 使用这个锁，而非 ``video_device->lock``；
队列 ioctl 的完整列表见前文。对于某些驱动，尤其是 USB 驱动，设置控制项
等命令可能耗时较长。使用独立的队列锁，可以避免摄像头正在调整曝光时
``VIDIOC_DQBUF`` 被这些命令阻塞。

也可以把两个锁指针都设为 ``NULL``，由驱动自行实现全部锁定。
使用 videobuf2 时，``queue->lock`` 必须指向用于串行化队列 ioctl
的锁。这样，在 ``VIDIOC_DQBUF`` 等待缓冲区到来时，可以先释放该锁，
然后重新获取。

热插拔设备断开时，应先取得 ``video_device`` 的锁，再调用
``v4l2_device_disconnect()``。若还使用了 ``queue->lock``，则须
先锁定 ``queue->lock``，再锁定 ``video_device->lock``。这能保证
调用断开函数时没有 ioctl 正在执行。

video_device注册
----------------

接下来你需要注册视频设备：这会为你创建一个字符设备。 ::

	err = video_register_device(vdev, VFL_TYPE_VIDEO, -1);
	if (err) {
		video_device_release(vdev); /* or kfree(my_vdev); */
		return err;
	}

如果 v4l2_device 父设备的 mdev 域为非 NULL 值，视频设备实体将自动
注册为媒体设备。

注册哪种设备是根据类型（type）参数。存在以下类型：

* ``VFL_TYPE_VIDEO``：视频输入/输出设备，节点名为 ``/dev/videoX``。
* ``VFL_TYPE_VBI``：垂直消隐数据设备，例如隐藏式字幕和图文电视，
  节点名为 ``/dev/vbiX``。
* ``VFL_TYPE_RADIO``：广播调谐器，节点名为 ``/dev/radioX``。
* ``VFL_TYPE_SUBDEV``：V4L2 子设备，节点名为 ``/dev/v4l-subdevX``。
* ``VFL_TYPE_SDR``：软件定义无线电调谐器，节点名为 ``/dev/swradioX``。
* ``VFL_TYPE_TOUCH``：触摸传感器，节点名为 ``/dev/v4l-touchX``。

最后一个参数让你确定一个所控制设备的设备节点号数量(例如 videoX 中的 X)。
通常你可以传入-1，让 v4l2 框架自己选择第一个空闲的编号。但是有时用户
需要选择一个特定的节点号。驱动允许用户通过驱动模块参数选择一个特定的
设备节点号是很普遍的。这个编号将会传递给这个函数，且 video_register_device
将会试图选择这个设备节点号。如果这个编号被占用，下一个空闲的设备节点
编号将被选中，并向内核日志中发送一个警告信息。

另一个使用场景是当驱动创建多个设备时。这种情况下，对不同的视频设备在
编号上使用不同的范围是很有用的。例如，视频捕获设备从 0 开始，视频
输出设备从 16 开始。所以你可以使用最后一个参数来指定设备节点号最小值，
而 v4l2 框架会试图选择第一个的空闲编号（等于或大于你提供的编号）。
如果失败，则会选择第一个空闲的编号。

由于这种情况下，你会忽略无法选择特定设备节点号的警告，则可调用
video_register_device_no_warn() 函数避免警告信息的产生。

只要设备节点被创建，一些属性也会同时创建。在 /sys/class/video4linux
目录中你会找到这些设备。例如进入其中的 video0 目录，你会看到
``name``、``dev_debug`` 和 ``index`` 属性。``name`` 属性值就是
video_device 结构体中的 ``name`` 域；``dev_debug`` 可用来启用
核心调试，详见下一节。

‘index’属性值就是设备节点的索引值：每次调用 video_register_device()，
索引值都递增 1 。第一个视频设备节点总是从索引值 0 开始。

用户可以设置 udev 规则，利用索引属性生成花哨的设备名（例如：用‘mpegX’
代表 MPEG 视频捕获设备节点）。

在设备成功注册后，就可以使用这些域：

- vfl_type: 传递给 video_register_device 的设备类型。
- minor: 已指派的次设备号。
- num: 设备节点编号 (例如 videoX 中的 X)。
- index: 设备索引号。

如果注册失败，你必须调用 video_device_release() 来释放已分配的
video_device 结构体；如果 video_device 是嵌入在自己创建的结构体中，
你也必须释放它。vdev->release() 回调不会在注册失败之后被调用，
你也不应试图在注册失败后注销设备。

视频设备调试
------------

每个视频、VBI、广播或软件定义无线电设备都在
``/sys/class/video4linux/<devX>/`` 下具有 ``dev_debug`` 属性。
它是一个位掩码，可启用文件操作日志：

* ``0x01``：记录 ioctl 名称和错误码；仅在同时设置 ``0x08`` 时
  记录 ``VIDIOC_(D)QBUF``。
* ``0x02``：记录 ioctl 名称、参数和错误码；
  ``VIDIOC_(D)QBUF`` 同样需要 ``0x08``。
* ``0x04``：记录 ``open``、``release``、``read``、``write``、
  ``mmap`` 和 ``get_unmapped_area`` 文件操作；``read`` 和
  ``write`` 还需要 ``0x08``。
* ``0x08``：记录 ``read``、``write``、``VIDIOC_QBUF`` 和
  ``VIDIOC_DQBUF``。
* ``0x10``：记录 ``poll`` 操作。
* ``0x20``：记录控制操作中的错误和消息。


video_device 注销
-----------------

当视频设备节点已被移除，不论是卸载驱动还是USB设备断开，你都应注销
它们::

	video_unregister_device(vdev);

这个操作将从 sysfs 中移除设备节点（导致 udev 将其从 /dev 中移除）。

video_unregister_device() 返回之后，就无法完成打开操作。尽管如此，
USB 设备的情况则不同，某些应用程序可能依然打开着其中一个已注销设备
节点。所以在注销之后，所有文件操作（当然除了 release ）也应返回错误值。

当最后一个视频设备节点的用户退出，则 vdev->release() 回调会被调用，
并且你可以做最后的清理操作。

不要忘记清理与视频设备相关的媒体入口（如果被初始化过）：

	media_entity_cleanup(&vdev->entity);

这可以在 release 回调中完成。


video_device 辅助函数
---------------------

一些有用的辅助函数如下：

- file/video_device 私有数据

你可以用以下函数在 video_device 结构体中设置/获取驱动私有数据::

    void *video_get_drvdata(struct video_device *vdev);
    void video_set_drvdata(struct video_device *vdev, void *data);

注意：在调用 video_register_device() 前执行 video_set_drvdata()
是安全的。

而以下函数::

    struct video_device *video_devdata(struct file *file);

返回 file 结构体中关联的 video_device 指针。

video_drvdata 辅助函数结合了 video_get_drvdata 和 video_devdata
的功能::

    void *video_drvdata(struct file *file);

你可以使用如下代码从 video_device 结构体中获取 v4l2_device 结构体
指针::

    struct v4l2_device *v4l2_dev = vdev->v4l2_dev;

- 设备节点名

video_device 设备节点在内核中的名称可以通过以下函数获得 ::

    const char *video_device_node_name(struct video_device *vdev);

这个名字被用户空间工具（例如 udev）作为提示信息使用。应尽可能使用
此功能，而非访问 video_device->num 和 video_device->minor 域。
