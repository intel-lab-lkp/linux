.. SPDX-License-Identifier: GPL-2.0

.. include:: ../../disclaimer-zh_CN.rst

:翻译:

 傅炜 Fu Wei <tekkamanninja@gmail.com>

:校译:

 傅炜 Fu Wei <tekkamanninja@gmail.com>

V4L2 事件
-------------

V4L2 事件机制提供了一个通用的方法将事件传递到用户空间。驱动必须使用
v4l2_fh 才能支持 V4L2 事件机制。


事件按文件句柄订阅。事件由 ``type`` 和可选的 ``id`` 指定；``id``
可以标识某个 V4L2 对象，例如一个控制项。未使用时 ``id`` 为 0。
因此，``(type, id)`` 这一对值唯一标识一个事件。

``v4l2_fh`` 的 ``subscribed`` 字段保存已订阅事件的列表。每次订阅
都会向该列表添加一个 ``v4l2_subscribed_event`` 结构体。每个结构体
末尾都有一个 ``v4l2_kevent`` 环形缓冲区，其大小由调用
``v4l2_event_subscribe()`` 的一方指定，用于保存驱动产生的事件。

每组 ``(type, id)`` 都有自己的环形缓冲区。因此，驱动在短时间内产生
大量同类事件时，不会覆盖其他类型的事件。如果同类事件数量超过缓冲区
容量，最早的事件会被丢弃，新事件则加入队列。

``v4l2_kevent`` 结构体还连接到 ``v4l2_fh`` 的 ``available`` 列表，
以便 ``VIDIOC_DQEVENT`` 确定先取出哪个事件。如果订阅关联到特定对象，
例如 V4L2 控制项，该对象也需要知道订阅者。此时可以通过 ``node``
字段，将 ``v4l2_subscribed_event`` 连接到对象的内部列表。

总之，``v4l2_fh`` 分别维护已订阅事件和可取事件两个列表；每个
``v4l2_subscribed_event`` 都有存放该类待处理事件的环形缓冲区；若订阅
关联到特定对象，对象也维护自己的订阅者列表。

此外，v4l2_subscribed_event 结构体内部有可供驱动设置的 merge() 和
replace() 回调，这些回调会在新事件产生且没有多余空间的时候被调用。
replace() 回调让你可以将早期事件的净荷替换为新事件的净荷，将早期
净荷的相关数据合并到替换进来的新净荷中。当该类型的事件仅分配了一个
kevent 结构体时，它将被调用。merge() 回调让你可以合并最早的事件净荷
到在它之后的那个事件净荷中。当该类型的事件分配了两个或更多 kevent
结构体时，它将被调用。

这种方法不会有状态信息丢失，只会导致中间步骤信息丢失。


关于 replace/merge 回调的一个不错的例子在 v4l2-event.c 中：用于
控制事件的 ctrls_replace() 和 ctrls_merge() 回调。

注意：这些回调可以在中断上下文中调用，所以它们必须尽快完成并退出。

有用的函数：

void v4l2_event_queue(struct video_device \*vdev, const struct v4l2_event \*ev)

  将事件加入视频设备的队列。驱动仅负责填充 type 和 data 域。
  其他域由 V4L2 填充。

订阅事件
~~~~~~~~

int v4l2_event_subscribe(struct v4l2_fh \*fh,
			 struct v4l2_event_subscription \*sub, unsigned elems,
			 const struct v4l2_subscribed_event_ops \*ops)

  video_device->ioctl_ops->vidioc_subscribe_event 必须检测驱动能
  产生特定 id 的事件。然后调用 v4l2_event_subscribe() 来订阅该事件。

  elems 参数是该事件的队列大小。若为 0，V4L2 框架将会（根据事件类型）
  填充默认值。

  ops 参数允许驱动指定一系列回调：

  * add:     当添加一个新监听者时调用（重复订阅同一个事件，此回调
      仅被执行一次）。
  * del:     当一个监听者停止监听时调用。
  * replace: 用“新”事件替换“旧”事件。
  * merge:   将“旧”事件合并到“新”事件中。

  这四个调用都是可选的，如果不想指定任何回调，则 ops 可为 NULL。

取消订阅事件
~~~~~~~~~~~~

int v4l2_event_unsubscribe(struct v4l2_fh \*fh,
			   struct v4l2_event_subscription \*sub)

  v4l2_ioctl_ops 结构体中的 vidioc_unsubscribe_event 回调函数。
  驱动程序可以直接使用 v4l2_event_unsubscribe() 实现退订事件过程。

  特殊的 V4L2_EVENT_ALL 类型，可用于退订所有事件。驱动可能在特殊
  情况下需要做此操作。

检查是否有待处理事件
~~~~~~~~~~~~~~~~~~~~

int v4l2_event_pending(struct v4l2_fh \*fh)

  返回未决事件的数量。有助于实现轮询（poll）操作。

事件的工作方式
~~~~~~~~~~~~~~

事件通过 poll 系统调用传递到用户空间。驱动可用
v4l2_fh->wait (wait_queue_head_t 类型)作为参数调用 poll_wait()。

事件分为标准事件和私有事件。新的标准事件必须使用可用的最小事件类型
编号。驱动必须从各自类别的起始编号开始分配事件。类型的编号起始为
V4L2_EVENT_PRIVATE_START + n * 1000 ，其中 n 为可用最小编号。每个
类型中的第一个事件类型编号是为以后的使用保留的，所以第一个可用事件
类型编号是‘class base + 1’。

V4L2 事件机制的使用实例可以在 OMAP3 ISP 驱动
``drivers/media/platform/ti/omap3isp`` 中找到。

子设备可以通过 ``V4L2_DEVICE_NOTIFY_EVENT`` 直接向 ``v4l2_device``
的通知函数发送事件。这样，桥接驱动就可以将发送事件的子设备映射到需要
获知该事件的相关视频节点。
