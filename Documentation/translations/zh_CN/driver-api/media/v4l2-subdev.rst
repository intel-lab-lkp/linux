.. SPDX-License-Identifier: GPL-2.0

.. include:: ../../disclaimer-zh_CN.rst

:翻译:

 傅炜 Fu Wei <tekkamanninja@gmail.com>

:校译:

 傅炜 Fu Wei <tekkamanninja@gmail.com>

V4L2 子设备
-----------------

许多驱动需要与子设备通信。这些设备可以完成各种任务，但通常它们负责
音视频复用和编解码。如网络摄像头的子设备通常是传感器和摄像头控制器。

这些一般为 I2C 接口设备，但并不一定都是。为了给驱动提供调用子设备的
统一接口，v4l2_subdev 结构体（v4l2-subdev.h）产生了。

每个子设备驱动都必须有一个 v4l2_subdev 结构体。这个结构体可以单独
代表一个简单的子设备，也可以嵌入到一个更大的结构体中，与更多设备状态
信息保存在一起。通常有一个下级设备结构体（比如：i2c_client）包含了
内核创建的设备数据。建议使用 v4l2_set_subdevdata() 将这个结构体的
指针保存在 v4l2_subdev 的私有数据域(dev_priv)中。这使得通过 v4l2_subdev
找到实际的低层总线特定设备数据变得容易。

你同时需要一个从低层结构体获取 v4l2_subdev 指针的方法。对于常用的
i2c_client 结构体，i2c_set_clientdata() 函数可用于保存一个 v4l2_subdev
指针；对于其他总线你可能需要使用其他相关函数。

桥驱动中也应保存每个子设备的私有数据，比如一个指向特定桥的各设备私有
数据的指针。为此 v4l2_subdev 结构体提供主机私有数据域(host_priv)，
并可通过 v4l2_get_subdev_hostdata() 和 v4l2_set_subdev_hostdata()
访问。

从总线桥驱动的视角，驱动加载子设备模块并以某种方式获得 v4l2_subdev
结构体指针。对于 i2c 总线设备相对简单：调用 i2c_get_clientdata()。
对于其他总线也需要做类似的操作。针对 I2C 总线上的子设备辅助函数帮你
完成了大部分复杂的工作。

每个 v4l2_subdev 都包含子设备驱动需要实现的函数指针（如果对此设备
不适用，可为NULL）。由于子设备可完成许多不同的工作，而在一个庞大的
函数指针结构体中通常仅有少数有用的函数实现其功能肯定不合适。所以，
函数指针根据其实现的功能被分类，每一类都有自己的函数指针结构体。

顶层函数指针结构体包含了指向各类函数指针结构体的指针，如果子设备驱动
不支持该类函数中的任何一个功能，则指向该类结构体的指针为NULL。

这些结构体定义如下::

    struct v4l2_subdev_core_ops {
        int (*log_status)(struct v4l2_subdev *sd);
        int (*init)(struct v4l2_subdev *sd, u32 val);
        ...
    };

    struct v4l2_subdev_tuner_ops {
        ...
    };

    struct v4l2_subdev_audio_ops {
        ...
    };

    struct v4l2_subdev_video_ops {
        ...
    };

    struct v4l2_subdev_pad_ops {
        ...
    };

    struct v4l2_subdev_ops {
        const struct v4l2_subdev_core_ops  *core;
        const struct v4l2_subdev_tuner_ops *tuner;
        const struct v4l2_subdev_audio_ops *audio;
        const struct v4l2_subdev_video_ops *video;
        const struct v4l2_subdev_pad_ops *pad;
    };

其中 core（核心）函数集通常可用于所有子设备，其他类别的实现依赖于
子设备。如视频设备可能不支持音频操作函数，反之亦然。

这样的设置在限制了函数指针数量的同时，还使增加新的操作函数和分类
变得较为容易。

子设备驱动可使用如下函数初始化 v4l2_subdev 结构体::

        v4l2_subdev_init(sd, &ops);

然后，你必须用一个唯一的名字初始化 subdev->name，并初始化模块的
owner 域。若使用 i2c 辅助函数，这些都会帮你处理好。

若需同媒体框架整合，且实体具有 pad，你必须调用
media_entity_pads_init() 初始化 v4l2_subdev 结构体中的
media_entity 结构体（entity 域）::

        struct media_pad *pads = &my_sd->pads;
        int err;

        err = media_entity_pads_init(&sd->entity, npads, pads);

pads 数组必须预先初始化。无须手动设置 media_entity 的 function 和
name 域，但如有必要，revision 域必须初始化。

当子设备节点（如有）被打开或关闭时，对 entity 的引用将被自动获取或释放。

在子设备被销毁之前，不要忘记清理 media_entity 结构体::

        media_entity_cleanup(&sd->entity);

如果子设备驱动实现了接收端 pad，可以在 ``v4l2_subdev_pad_ops`` 中
设置 ``link_validate``，提供自己的链接验证函数。管道中每条链接都会
调用接收端的这一操作；驱动仍须验证子设备与视频节点之间的格式配置。

如果 link_validate 操作没有设置，默认的 v4l2_subdev_link_validate_default()
函数将会被调用。这个函数保证宽、高和媒体总线像素格式在链接的收发两端
都一致。子设备驱动除了它们自己的检测外，也可以自由使用这个函数以执行
上面提到的检查。

子设备注册
~~~~~~~~~~

目前有两种向 V4L2 核心注册子设备的方法。传统方式由桥接驱动注册，适用于
桥接驱动掌握所连接子设备的完整信息，并且知道何时注册它们的情况，例如
SoC 或复杂 PCI(e) 板卡内的视频处理单元、USB 摄像头或 SoC 所连接的
传感器。另一种方式是异步注册：例如在设备树系统中，I2C 设备节点中的
子设备信息可以独立于桥接设备出现。两种方式只影响探测过程；运行时桥接
设备与子设备的交互方式相同。

同步注册子设备
^^^^^^^^^^^^^^

同步注册时，设备（桥接）驱动须向 ``v4l2_device`` 注册
``v4l2_subdev``::

        int err = v4l2_device_register_subdev(v4l2_dev, sd);

如果子设备模块在它注册前消失，这个操作可能失败。在这个函数成功返回后，
subdev->dev 域就指向了 v4l2_device。

如果 v4l2_device 父设备的 mdev 域为非 NULL 值，则子设备实体将被自动
注册为媒体设备。

注销子设备则可用如下函数::

        v4l2_device_unregister_subdev(sd);

此后，子设备模块就可卸载，且 sd->dev == NULL。

.. _media-registering-async-subdevs-zh:

异步注册子设备
^^^^^^^^^^^^^^

异步注册时，子设备的探测可以独立于桥接驱动启动。子设备驱动须确认探测
所需条件均已满足，例如主时钟可用；条件不满足时可返回
``-EPROBE_DEFER``，请求稍后重新探测。条件满足后，调用
``v4l2_async_register_subdev()`` 注册；调用
``v4l2_async_unregister_subdev()`` 注销。异步注册的子设备保存在
全局列表中，等待桥接驱动匹配。

在调用 ``v4l2_async_register_subdev()`` 之前，驱动必须完成子设备的
全部初始化，包括启用运行时电源管理，因为注册完成后子设备立即可被访问。

异步子设备通知器
^^^^^^^^^^^^^^^^

桥接驱动须调用 ``v4l2_async_nf_register()`` 注册通知器，并调用
``v4l2_async_nf_unregister()`` 注销。释放已注销通知器的内存前，还须
调用 ``v4l2_async_nf_cleanup()`` 清理。注册前，应先调用
``v4l2_async_nf_init()`` 初始化通知器，再为桥接设备建立所需的异步
连接描述符列表。可通过 ``v4l2_async_nf_add_fwnode()``、
``v4l2_async_nf_add_fwnode_remote()`` 和 ``v4l2_async_nf_add_i2c()``
添加连接。

异步连接描述符表示驱动尚未完成探测的外部子设备连接。当对应子设备可用时，
可以据此建立媒体数据链接或辅助链接。一个子设备可能对应一个或多个异步连接；
添加描述符时还不知道最终匹配结果。系统会在发现匹配的子设备时逐个绑定连接。

子设备的异步通知器
^^^^^^^^^^^^^^^^^^

异步注册的子设备驱动也可以注册通知器。流程与桥接驱动相似，但应改用
``v4l2_async_subdev_nf_init()`` 初始化。子设备通知器只有在 V4L2 设备
可用时才能完成绑定；也就是说，必须存在经由异步子设备和通知器通向某个
非子设备通知器的路径。

摄像头传感器驱动的异步注册辅助函数
^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^^

``v4l2_async_register_subdev_sensor()`` 帮助传感器驱动注册自身的
异步连接，同时注册通知器，并为固件中发现的镜头和闪光灯设备注册异步连接。
调用 ``v4l2_async_unregister_subdev()`` 注销子设备时，也会注销并清理
该通知器。

异步子设备通知器示例
^^^^^^^^^^^^^^^^^^^^

添加函数分配的异步连接描述符类型为 ``v4l2_async_connection``，
通常嵌入在驱动专用结构体中，并且必须是该结构体的第一个成员。例如::

    struct my_async_connection {
        struct v4l2_async_connection asc;
        ...
    };

    struct my_async_connection *my_asc;
    struct fwnode_handle *ep;

    ...

    my_asc = v4l2_async_nf_add_fwnode_remote(&notifier, ep,
                                              struct my_async_connection);
    fwnode_handle_put(ep);

    if (IS_ERR(my_asc))
        return PTR_ERR(my_asc);

异步子设备通知器回调
^^^^^^^^^^^^^^^^^^^^

V4L2 核心用连接描述符匹配异步注册的子设备。匹配时调用通知器的
``.bound()`` 回调；所有连接绑定后调用 ``.complete()``；连接从系统
移除时调用 ``.unbind()``。这三个回调都是可选的。

驱动可以在包含 ``v4l2_async_connection`` 的专用结构体中保存数据。
若释放结构体时需对这些数据做特殊处理，应实现通知器的
``.destroy()`` 回调。框架会在释放连接描述符前调用它。

调用子设备操作
~~~~~~~~~~~~~~

``v4l2_subdev`` 是通用结构体，不包含底层硬件的专有信息。例如，一个驱动
可以同时包含通过 I2C 总线和 GPIO 引脚控制的子设备。这种区别只在配置设备
时有影响；子设备注册后，调用者无须再区分它们。

注册子设备后，可通过以下方式直接调用其操作函数::

        err = sd->ops->core->g_std(sd, &norm);

但使用如下宏会比较容易且合适::

        err = v4l2_subdev_call(sd, core, g_std, &norm);

这个宏将会做 NULL 指针检查，如果 subdev 为 NULL，则返回-ENODEV；如果
subdev->core 或 subdev->core->g_std 为 NULL，则返回 -ENOIOCTLCMD；
否则将返回 subdev->ops->core->g_std ops 调用的实际结果。

有时也可能同时调用所有或一系列子设备的某个操作函数::

        v4l2_device_call_all(v4l2_dev, 0, core, g_std, &norm);

任何不支持此操作的子设备都会被跳过，并忽略错误返回值。但如果你需要
检查出错码，则可使用如下函数::

        err = v4l2_device_call_until_err(v4l2_dev, 0, core, g_std, &norm);

除 -ENOIOCTLCMD 外的任何错误都会跳出循环并返回错误值。如果（除 -ENOIOCTLCMD
外）没有错误发生，则返回 0。

对于以上两个函数的第二个参数为组 ID。如果为 0，则所有子设备都会执行
这个操作。如果为非 0 值，则只有那些组 ID 匹配的子设备才会执行此操作。
在桥驱动注册一个子设备前，可以设置 sd->grp_id 为任何期望值（默认值为
0）。这个值属于桥驱动，且子设备驱动将不会修改和使用它。

组 ID 赋予了桥驱动更多对于如何调用回调的控制。例如，电路板上有多个
音频芯片，每个都有改变音量的能力。但当用户想要改变音量的时候，通常
只有一个会被实际使用。你可以对这样的子设备设置组 ID 为（例如 AUDIO_CONTROLLER）
并在调用 v4l2_device_call_all() 时指定它为组 ID 值。这就保证了只有
需要的子设备才会执行这个回调。

如果子设备需要通知它的 v4l2_device 父设备一个事件，可以调用
v4l2_subdev_notify(sd, notification, arg)。这个宏检查是否有一个
notify() 回调被注册，如果没有，返回 -ENODEV。否则返回 notify() 调用
结果。

V4L2 子设备用户空间API
----------------------

传统上，桥接驱动向用户空间提供一个或多个视频节点，并在响应视频节点
操作时，通过 ``v4l2_subdev_ops`` 控制子设备，以隐藏底层硬件的复杂性。
复杂设备可能需要比视频节点提供的更细粒度的控制。实现媒体控制器 API
的桥接驱动可以选择让用户空间直接访问子设备操作。

可以在 /dev 中创建名为 v4l-subdevX 设备节点，以通过其直接访问子设备。
如果子设备支持用户空间直接配置，必须在注册前设置 V4L2_SUBDEV_FL_HAS_DEVNODE
标志。

注册子设备之后， v4l2_device 驱动会通过调用 v4l2_device_register_subdev_nodes()
函数为所有已注册并设置了 V4L2_SUBDEV_FL_HAS_DEVNODE 的子设备创建
设备节点。这些设备节点会在子设备注销时自动删除。

这些设备节点处理 V4L2 API 的一个子集。

``VIDIOC_QUERYCTRL``、
``VIDIOC_QUERYMENU``、
``VIDIOC_G_CTRL``、
``VIDIOC_S_CTRL``、
``VIDIOC_G_EXT_CTRLS``、
``VIDIOC_S_EXT_CTRLS`` 和
``VIDIOC_TRY_EXT_CTRLS``：

        这些控制 ioctl 与 V4L2 中定义的一致。它们的行为相同，唯一的
        不同是它们只处理子设备的控制实现。根据驱动程序，这些控制也
        可以通过一个（或多个） V4L2 设备节点访问。

``VIDIOC_DQEVENT``、
``VIDIOC_SUBSCRIBE_EVENT`` 和
``VIDIOC_UNSUBSCRIBE_EVENT``：

        这些事件 ioctl 与 V4L2 中定义的一致。它们的行为相同，唯一的
        不同是它们只处理子设备产生的事件。根据驱动程序，这些事件也
        可以通过一个（或多个） V4L2 设备节点上报。

        要使用事件通知的子设备驱动，须在注册子设备前设置
        ``v4l2_subdev`` 的 ``V4L2_SUBDEV_FL_HAS_EVENTS`` 标志。
        注册完成后，可以像通常一样通过子设备节点将事件入队。

        为正确支持事件机制，poll() 文件操作也应被实现。

私有 ioctls

        不在以上列表中的所有 ioctls 会通过 core::ioctl 操作直接传递
        给子设备驱动。

只读子设备用户空间 API
----------------------

通过 ``v4l2_subdev_ops`` 直接调用内核 API 来控制所连接子设备的桥接驱动，
通常不希望用户空间通过子设备节点修改同一组参数，因此一般不会注册节点。
但有时允许用户空间通过只读 API 查看当前配置很有用：应用可以检查子设备，
却不能改变其参数。

例如计算摄影应用需要了解传感器在每种输出分辨率下的跳行、像素合并、裁剪
和缩放配置。桥接驱动可以为此通过只读接口开放子设备操作。

对于设置了 ``V4L2_SUBDEV_FL_HAS_DEVNODE`` 的全部已注册子设备，
``v4l2_device`` 驱动可调用
``v4l2_device_register_ro_subdev_nodes()`` 创建只读设备节点。
这些节点对以下 ioctl 的访问受到限制：

* ``VIDIOC_SUBDEV_S_FMT``、``VIDIOC_SUBDEV_S_CROP`` 和
  ``VIDIOC_SUBDEV_S_SELECTION``：只有操作 ``V4L2_SUBDEV_FORMAT_TRY``
  格式及选区矩形时才允许调用。
* ``VIDIOC_SUBDEV_S_FRAME_INTERVAL``、``VIDIOC_SUBDEV_S_DV_TIMINGS``
  和 ``VIDIOC_SUBDEV_S_STD``：不允许调用。

如果 ioctl 不被允许，或者要修改的格式设为
``V4L2_SUBDEV_FORMAT_ACTIVE``，核心会返回负错误码，并将 ``errno``
设为 ``-EPERM``。


I2C 子设备驱动
--------------

由于这些驱动很常见，内核提供了专用辅助函数（``v4l2-common.h``），让这些
设备的使用更加容易。

添加 v4l2_subdev 支持的推荐方法是让 I2C 驱动将 v4l2_subdev 结构体
嵌入到为每个 I2C 设备实例创建的状态结构体中。而最简单的设备没有状态
结构体，此时可以直接创建一个 v4l2_subdev 结构体。

一个典型的状态结构体如下所示（‘chipname’用芯片名代替）::

    struct chipname_state {
        struct v4l2_subdev sd;
        ...  /* 附加的状态域*/
    };

初始化 v4l2_subdev 结构体的方法如下::

        v4l2_i2c_subdev_init(&state->sd, client, subdev_ops);

这个函数将填充 v4l2_subdev 结构体中的所有域，并保证 v4l2_subdev 和
i2c_client 都指向彼此。

同时，你也应该为从 v4l2_subdev 指针找到 chipname_state 结构体指针
添加一个辅助内联函数。 ::

    static inline struct chipname_state *to_state(struct v4l2_subdev *sd)
    {
        return container_of(sd, struct chipname_state, sd);
    }

使用以下函数可以通过 v4l2_subdev 结构体指针获得 i2c_client 结构体
指针::

        struct i2c_client *client = v4l2_get_subdevdata(sd);

而以下函数则相反，通过 i2c_client 结构体指针获得 v4l2_subdev 结构体
指针::

        struct v4l2_subdev *sd = i2c_get_clientdata(client);

调用 ``remove()`` 回调时，必须调用
``v4l2_device_unregister_subdev(sd)``。此操作会从桥接驱动中注销
子设备；即使子设备从未注册，调用此函数也是安全的。

必须这样做的原因是：当桥驱动注销 i2c 适配器时，remove()回调函数
会被那个适配器上的 i2c 设备调用。此后，相应的 v4l2_subdev 结构体
就不再有效，所以必须先注销它们。在 ``remove()`` 回调中调用
v4l2_device_unregister_subdev(sd)，可以保证执行总是正确的。


桥接驱动还可以使用一些辅助函数::

    struct v4l2_subdev *sd = v4l2_i2c_new_subdev(v4l2_dev, adapter,
               "module_foo", "chipid", 0x36, NULL);

这个函数会加载给定的模块（如果没有模块需要加载，可以为 NULL），
并用给定的 i2c 适配器结构体指针（i2c_adapter）和 器件地址（chip/address）
作为参数调用 i2c_new_client_device()。如果一切顺利，就会向 v4l2_device
注册子设备。

你也可以利用 v4l2_i2c_new_subdev()的最后一个参数，传递一个可能的
I2C 地址数组，让函数自动探测。这些探测地址只有在前一个参数为 0 的
情况下使用。非零参数意味着你知道准确的 i2c 地址，所以此时无须进行
探测。

如果出错，两个函数都返回 NULL。

注意：传递给 v4l2_i2c_new_subdev()的 chipid 通常与模块名一致。
它允许你指定一个芯片的变体，比如“saa7114”或“saa7115”。一般通过
i2c 驱动自动探测。chipid 的使用是在今后需要深入了解的事情。这个与
i2c 驱动不同，较容易混淆。要知道支持哪些芯片变体，你可以查阅 i2c
驱动代码的 i2c_device_id 表，上面列出了所有可能支持的芯片。

还有一个辅助函数：``v4l2_i2c_new_subdev_board()`` 接收
``i2c_board_info`` 结构体，将其传给 I2C 驱动，代替原先单独传递的
``irq``、``platform_data`` 和 ``addr`` 参数。

如果子设备支持核心操作 ``s_config``，则在子设备设置完成后，以
``irq`` 和 ``platform_data`` 为参数调用该操作。
``v4l2_i2c_new_subdev()`` 会在内部调用
``v4l2_i2c_new_subdev_board()``，并用 ``client_type`` 和 ``addr``
填充 ``i2c_board_info``。

集中管理的子设备活动状态
------------------------

传统上，V4L2 子设备驱动自行维护活动配置的内部状态。例如，驱动可以为每个
pad 保存一个 ``v4l2_mbus_framefmt``，并以类似方式保存裁剪和合成矩形。

除活动配置外，V4L2 核心还为每个子设备文件句柄管理一个
``v4l2_subdev_state``，用于保存尝试配置（try configuration）。

为简化子设备驱动，V4L2 子设备 API 现在可选用由核心集中管理的活动配置，
以 ``v4l2_subdev_state`` 表示。活动状态实例保存在子设备自身的
``v4l2_subdev`` 结构体中；核心还为每个打开的文件句柄分配尝试状态，
以保存该文件句柄对应的尝试配置。

驱动可以选择使用这种状态管理方式：在注册子设备之前调用
``v4l2_subdev_init_finalize()`` 初始化状态，并在注销子设备之前调用
``v4l2_subdev_cleanup()`` 释放资源。核心会为每个打开的文件句柄自动
分配并初始化尝试状态，关闭文件句柄时将其释放。

同时使用活动格式和尝试格式的子设备操作，通过 ``state`` 参数取得正确
的状态。调用者须用 ``v4l2_subdev_lock_state()`` 和
``v4l2_subdev_unlock_state()`` 加锁与解锁；也可以通过
``v4l2_subdev_call_state_active()`` 宏调用操作，由它处理活动状态。

没有接收 ``state`` 参数的操作隐式作用于子设备的活动状态。驱动可调用
``v4l2_subdev_lock_and_get_active_state()`` 独占访问，并同样通过
``v4l2_subdev_unlock_state()`` 释放。驱动绝不能绕开这些辅助函数，
直接访问 ``v4l2_subdev`` 或文件句柄中保存的状态。

V4L2 核心会向子设备操作传入正确的尝试状态或活动状态，但许多旧驱动通过
``v4l2_subdev_call()`` 调用操作时传入 ``NULL`` 状态。对于让核心管理
活动状态的子设备驱动，这会造成问题，因为它们需要收到适当的状态参数。
为便于逐步转换，``v4l2_subdev_call()`` 增加了一层包装：遇到 ``NULL``
时，它通过 ``v4l2_subdev_lock_and_get_active_state()`` 获取并锁定
被调用方的活动状态，并在调用结束后解锁。

完整的子设备状态实际上由 ``v4l2_subdev_state``、子设备控制项和驱动
内部状态三部分组成。将来这些部分应合并；目前可以共享一个锁来协调它们。
``v4l2_ctrl_handler`` 已通过 ``lock`` 指针支持这种方式。驱动可在调用
``v4l2_subdev_init_finalize()`` 前设置::

    sd->ctrl_handler->lock = &priv->mutex;
    sd->state_lock = &priv->mutex;

这样，控制项和状态就共用驱动的私有互斥锁。

多路流、复用媒体 pad 和内部路由
-------------------------------

子设备驱动可以设置 ``V4L2_SUBDEV_FL_STREAMS`` 标志，并实现由核心
管理的活动状态、路由和按流配置，以支持复用流。
