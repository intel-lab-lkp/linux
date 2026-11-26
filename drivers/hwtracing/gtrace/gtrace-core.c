// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2026 Qualcomm Technologies, Inc.
 *
 */

#include <linux/cpumask.h>
#include <linux/export.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/percpu.h>
#include <linux/spinlock.h>
#include <linux/xarray.h>
#include <linux/gtrace.h>

#define GTRACE_POLL_TIMEOUT_US_DEFAULT	10

/* Mutex to serialize component registration/unregistration */
static DEFINE_MUTEX(gtrace_mutex);

/* Per-CPU source instances */
static DEFINE_PER_CPU(struct gtrace_component *, gtrace_cpu_source_comp);

/* gtrace comp specific data, to be used by core functions only */
struct gtrace_comp_priv {
	struct gtrace_component comp;
	/*
	 * Protects ready, start_count and owner. Serializes start/stop against other
	 * paths sharing this component and against driver removal. For a sink, also
	 * serializes against gtrace_path_copyto_auxbuf().
	 * Raw because the PMU start/stop callbacks are called with the rq_lock held.
	 */
	raw_spinlock_t lock;
	u32 type_idx;
	u32 start_count;
	pid_t owner;
	bool ready;
	bool visited;
};

#define to_gtrace_comp_priv(__comp)	\
	container_of_const(__comp, struct gtrace_comp_priv, comp)

/* Component type based id generator */
struct gtrace_type_idx {
	/* Lock to protect the type ID generator */
	struct mutex lock;
	struct xarray xa;
};

/* Array of component type based id generator */
static struct gtrace_type_idx gtrace_type_idx_array[GTRACE_COMPONENT_TYPE_MAX];

static int gtrace_alloc_type_idx(struct gtrace_component *comp)
{
	struct gtrace_comp_priv *cpriv = to_gtrace_comp_priv(comp);
	struct gtrace_type_idx *gidx;
	u32 idx;
	int ret;

	if (comp->id.type >= GTRACE_COMPONENT_TYPE_MAX)
		return -EINVAL;

	gidx = &gtrace_type_idx_array[comp->id.type];
	mutex_lock(&gidx->lock);
	ret = xa_alloc(&gidx->xa, &idx, comp, xa_limit_32b, GFP_KERNEL);
	mutex_unlock(&gidx->lock);
	if (ret)
		return ret;

	cpriv->type_idx = idx;
	return 0;
}

static void gtrace_free_type_idx(struct gtrace_component *comp)
{
	struct gtrace_comp_priv *cpriv = to_gtrace_comp_priv(comp);
	struct gtrace_type_idx *gidx;

	if (comp->id.type >= GTRACE_COMPONENT_TYPE_MAX)
		return;

	gidx = &gtrace_type_idx_array[comp->id.type];
	mutex_lock(&gidx->lock);
	xa_erase(&gidx->xa, cpriv->type_idx);
	mutex_unlock(&gidx->lock);
}

static void __init gtrace_init_type_idx(void)
{
	struct gtrace_type_idx *gidx;
	int i;

	for (i = 0; i < GTRACE_COMPONENT_TYPE_MAX; i++) {
		gidx = &gtrace_type_idx_array[i];
		mutex_init(&gidx->lock);
		xa_init_flags(&gidx->xa, XA_FLAGS_ALLOC);
	}
}

const struct gtrace_component_id *gtrace_match_id(struct gtrace_component *comp,
						  const struct gtrace_component_id *ids)
{
	const struct gtrace_component_id *id;

	if (!ids)
		return NULL;

	for (id = ids; id->type != GTRACE_COMPONENT_TYPE_NONE; id++) {
		if (comp->id.type != id->type)
			continue;

		return id;
	}

	return NULL;
}
EXPORT_SYMBOL_GPL(gtrace_match_id);

static int gtrace_match_device(struct device *dev, const struct device_driver *drv)
{
	const struct gtrace_driver *gtdrv = to_gtrace_driver(drv);
	struct gtrace_component *comp = to_gtrace_component(dev);

	return gtrace_match_id(comp, gtdrv->id_table) ? 1 : 0;
}

static int gtrace_probe(struct device *dev)
{
	const struct gtrace_driver *gtdrv = to_gtrace_driver(dev->driver);
	struct gtrace_component *comp = to_gtrace_component(dev);
	struct gtrace_comp_priv *cpriv = to_gtrace_comp_priv(comp);
	unsigned long flags;
	int ret = 0;

	if (gtdrv->probe)
		ret = gtdrv->probe(comp);

	if (!ret) {
		raw_spin_lock_irqsave(&cpriv->lock, flags);
		cpriv->ready = true;
		raw_spin_unlock_irqrestore(&cpriv->lock, flags);
	}

	return ret;
}

static void gtrace_remove(struct device *dev)
{
	const struct gtrace_driver *gtdrv = to_gtrace_driver(dev->driver);
	struct gtrace_component *comp = to_gtrace_component(dev);
	struct gtrace_comp_priv *cpriv = to_gtrace_comp_priv(comp);
	unsigned long flags;

	raw_spin_lock_irqsave(&cpriv->lock, flags);
	cpriv->ready = false;
	raw_spin_unlock_irqrestore(&cpriv->lock, flags);
	if (gtdrv->remove)
		gtdrv->remove(comp);
}

static const struct bus_type gtrace_bustype = {
	.name	= "gtrace",
	.match	= gtrace_match_device,
	.probe	= gtrace_probe,
	.remove	= gtrace_remove,
};

struct gtrace_fwnode_match_data {
	struct fwnode_handle *fwnode;
	struct gtrace_component *match;
};

static int gtrace_match_fwnode(struct device *dev, void *data)
{
	struct gtrace_component *comp = to_gtrace_component(dev);
	struct gtrace_fwnode_match_data *d = data;

	if (device_match_fwnode(&comp->dev, d->fwnode)) {
		gtrace_get_component(comp);
		d->match = comp;
		return 1;
	}

	return 0;
}

struct gtrace_component *gtrace_find_by_fwnode(struct fwnode_handle *fwnode)
{
	struct gtrace_fwnode_match_data d = { .fwnode = fwnode, .match = NULL };
	int ret;

	mutex_lock(&gtrace_mutex);
	ret = bus_for_each_dev(&gtrace_bustype, NULL, &d, gtrace_match_fwnode);
	mutex_unlock(&gtrace_mutex);
	if (ret < 0)
		return ERR_PTR(ret);

	return d.match;
}
EXPORT_SYMBOL_GPL(gtrace_find_by_fwnode);

int gtrace_poll_bit(struct gtrace_platform_data *pdata, int offset,
		    int bit, int bitval, int timeout)
{
	u32 val;

	if (timeout <= 0)
		timeout = GTRACE_POLL_TIMEOUT_US_DEFAULT;

	return read_poll_timeout_atomic(gtrace_read32, val,
					((val >> bit) & 0x1) == bitval,
					1, timeout, false, pdata, offset);
}
EXPORT_SYMBOL_GPL(gtrace_poll_bit);

int gtrace_enable_component(struct gtrace_component *comp)
{
	const struct gtrace_hw_ops *ops = comp->pdata->hw_ops;

	if (!ops || !ops->enable)
		return -EOPNOTSUPP;

	return ops->enable(comp->pdata);
}
EXPORT_SYMBOL_GPL(gtrace_enable_component);

int gtrace_disable_component(struct gtrace_component *comp)
{
	const struct gtrace_hw_ops *ops = comp->pdata->hw_ops;

	if (!ops || !ops->disable)
		return -EOPNOTSUPP;

	return ops->disable(comp->pdata);
}
EXPORT_SYMBOL_GPL(gtrace_disable_component);

int gtrace_reset_component(struct gtrace_component *comp)
{
	const struct gtrace_hw_ops *ops = comp->pdata->hw_ops;

	if (!ops || !ops->reset)
		return -EOPNOTSUPP;

	return ops->reset(comp->pdata);
}
EXPORT_SYMBOL_GPL(gtrace_reset_component);

static int __gtrace_walk_output_components(struct gtrace_component *comp,
					   bool *stop, void *priv,
					   int (*fn)(struct gtrace_component *comp, bool *stop,
						     struct gtrace_connection *stop_conn,
						     void *priv))
{
	struct gtrace_comp_priv *cpriv = to_gtrace_comp_priv(comp);
	struct gtrace_connection *conn, *stop_conn = NULL;
	struct gtrace_platform_data *pdata = comp->pdata;
	int i, ret;

	if (cpriv->visited) {
		dev_err(&comp->dev, "loop detected, please fix the firmware\n");
		return -ELOOP;
	}
	cpriv->visited = true;

	for (i = 0; i < pdata->nr_outconns; i++) {
		conn = pdata->outconns[i];
		ret = __gtrace_walk_output_components(conn->dest_comp, stop, priv, fn);
		if (ret) {
			cpriv->visited = false;
			return ret;
		}

		if (*stop) {
			stop_conn = conn;
			break;
		}
	}

	ret = fn(comp, stop, stop_conn, priv);
	cpriv->visited = false;

	return ret;
}

int gtrace_walk_output_components(struct gtrace_component *comp, void *priv,
				  int (*fn)(struct gtrace_component *comp, bool *stop,
					    struct gtrace_connection *stop_conn,
					    void *priv))
{
	bool stop = false;
	int ret;

	if (!comp || !fn)
		return -EINVAL;

	mutex_lock(&gtrace_mutex);
	ret = __gtrace_walk_output_components(comp, &stop, priv, fn);
	mutex_unlock(&gtrace_mutex);

	return ret;
}
EXPORT_SYMBOL_GPL(gtrace_walk_output_components);

struct gtrace_component *gtrace_cpu_source(unsigned int cpu)
{
	struct gtrace_component *comp;

	if (!cpu_present(cpu))
		return NULL;

	mutex_lock(&gtrace_mutex);
	comp = per_cpu(gtrace_cpu_source_comp, cpu);
	if (comp)
		gtrace_get_component(comp);
	mutex_unlock(&gtrace_mutex);

	return comp;
}
EXPORT_SYMBOL_GPL(gtrace_cpu_source);

/* NULL target removes all input connections; otherwise remove only the chosen input connection. */
static int gtrace_cleanup_inconns(struct gtrace_component *comp,
				  struct gtrace_connection *target)
{
	struct gtrace_platform_data *pdata = comp->pdata;
	struct gtrace_connection *conn;
	int i;

	lockdep_assert_held(&gtrace_mutex);

	for (i = 0; i < pdata->nr_inconns; i++) {
		conn = pdata->inconns[i];
		if (!conn || (target && conn != target))
			continue;
		pdata->inconns[i] = NULL;
		conn->dest_comp = NULL;
		gtrace_put_component(comp);
		if (target)
			return 1;
	}

	return 0;
}

static int gtrace_cleanup_inconn(struct device *dev, void *data)
{
	struct gtrace_component *comp = to_gtrace_component(dev);
	struct gtrace_connection *conn = data;

	if (!device_match_fwnode(&comp->dev, conn->dest_fwnode))
		return 0;

	return gtrace_cleanup_inconns(comp, conn);
}

static void gtrace_cleanup_inconns_from_outconns(struct gtrace_component *comp)
{
	struct gtrace_platform_data *pdata = comp->pdata;
	struct gtrace_connection *conn;
	int i;

	lockdep_assert_held(&gtrace_mutex);

	for (i = 0; i < pdata->nr_outconns; i++) {
		conn = pdata->outconns[i];
		conn->src_comp = NULL;
		bus_for_each_dev(&gtrace_bustype, NULL, conn, gtrace_cleanup_inconn);
	}
}

static int gtrace_setup_inconn(struct device *dev, void *data)
{
	struct gtrace_component *comp = to_gtrace_component(dev);
	struct gtrace_platform_data *pdata = comp->pdata;
	struct gtrace_connection *conn = data;
	int i;

	if (device_match_fwnode(&comp->dev, conn->dest_fwnode)) {
		for (i = 0; i < pdata->nr_inconns; i++) {
			if (pdata->inconns[i])
				continue;
			pdata->inconns[i] = conn;
			return 1;
		}
		return -ENOSPC;
	}

	return 0;
}

static int gtrace_setup_inconns_from_outconns(struct gtrace_component *comp)
{
	struct gtrace_platform_data *pdata = comp->pdata;
	struct gtrace_connection *conn;
	int i, ret;

	lockdep_assert_held(&gtrace_mutex);

	for (i = 0; i < pdata->nr_outconns; i++) {
		conn = pdata->outconns[i];
		ret = bus_for_each_dev(&gtrace_bustype, NULL, conn, gtrace_setup_inconn);
		if (ret < 0) {
			gtrace_cleanup_inconns_from_outconns(comp);
			return ret;
		}
	}

	return 0;
}

/**
 * gtrace_release_outconns - Release references owned by output connections.
 * @pdata: Platform data containing detached or unregistered connections.
 *
 * Use on probe failure before registration, or after detaching the topology
 * during unregistration.
 */
void gtrace_release_outconns(struct gtrace_platform_data *pdata)
{
	struct gtrace_connection *conn;
	int i;

	for (i = 0; i < pdata->nr_outconns; i++) {
		conn = pdata->outconns[i];
		if (!conn)
			continue;
		if (conn->dest_comp) {
			gtrace_put_component(conn->dest_comp);
			conn->dest_comp = NULL;
		}
		fwnode_handle_put(conn->dest_fwnode);
		conn->dest_fwnode = NULL;
	}
}
EXPORT_SYMBOL_GPL(gtrace_release_outconns);

static void gtrace_component_release(struct device *dev)
{
	struct gtrace_component *comp = to_gtrace_component(dev);
	struct gtrace_comp_priv *cpriv = to_gtrace_comp_priv(comp);

	fwnode_handle_put(comp->dev.fwnode);
	gtrace_free_type_idx(comp);
	kfree(cpriv);
}

struct gtrace_component *gtrace_register_component(struct gtrace_component_id *id,
						   const char *name,
						   struct gtrace_platform_data *pdata)
{
	struct gtrace_connection *conn;
	struct gtrace_component *comp;
	struct gtrace_comp_priv *cpriv;
	bool is_source;
	int bound_cpu, i, ret = 0;

	if (!id || id->type <= GTRACE_COMPONENT_TYPE_NONE ||
	    id->type >= GTRACE_COMPONENT_TYPE_MAX) {
		ret = -EINVAL;
		goto err_out;
	}

	if (!pdata || !pdata->dev) {
		ret = -EINVAL;
		goto err_out;
	}

	bound_cpu = pdata->bound_cpu;
	is_source = gtrace_is_source(pdata);

	for (i = 0; i < pdata->nr_inconns; i++) {
		if (pdata->inconns[i]) {
			ret = -EINVAL;
			goto err_out;
		}
	}

	for (i = 0; i < pdata->nr_outconns; i++) {
		conn = pdata->outconns[i];
		if (!conn || conn->src_port < 0 || conn->src_comp ||
		    !device_match_fwnode(pdata->dev, conn->src_fwnode) ||
		    conn->dest_port < 0 || !conn->dest_fwnode || !conn->dest_comp) {
			ret = -EINVAL;
			goto err_out;
		}
	}

	if (bound_cpu >= 0 && !cpu_present(bound_cpu)) {
		ret = -EINVAL;
		goto err_out;
	}

	cpriv = kzalloc(sizeof(*cpriv), GFP_KERNEL);
	if (!cpriv) {
		ret = -ENOMEM;
		goto err_out;
	}
	raw_spin_lock_init(&cpriv->lock);
	comp = &cpriv->comp;
	comp->pdata = pdata;
	comp->id = *id;
	ret = gtrace_alloc_type_idx(comp);
	if (ret) {
		kfree(cpriv);
		goto err_out;
	}

	comp->dev.parent = pdata->dev;
	comp->dev.coherent_dma_mask = pdata->dev->coherent_dma_mask;
	comp->dev.release = gtrace_component_release;
	comp->dev.bus = &gtrace_bustype;
	comp->dev.fwnode = fwnode_handle_get(dev_fwnode(pdata->dev));
	dev_set_name(&comp->dev, "%s-%u", name ? name : "comp", cpriv->type_idx);

	mutex_lock(&gtrace_mutex);

	ret = device_register(&comp->dev);
	if (ret) {
		put_device(&comp->dev);
		goto err_out_unlock;
	}

	for (i = 0; i < pdata->nr_outconns; i++) {
		conn = pdata->outconns[i];
		conn->src_comp = comp;
	}

	ret = gtrace_setup_inconns_from_outconns(comp);
	if (ret < 0) {
		device_unregister(&comp->dev);
		goto err_out_unlock;
	}

	if (bound_cpu >= 0 && is_source) {
		gtrace_get_component(comp);
		per_cpu(gtrace_cpu_source_comp, bound_cpu) = comp;
	}

	mutex_unlock(&gtrace_mutex);

	return comp;

err_out_unlock:
	mutex_unlock(&gtrace_mutex);
err_out:
	return ERR_PTR(ret);
}
EXPORT_SYMBOL_GPL(gtrace_register_component);

void gtrace_unregister_component(struct gtrace_component *comp)
{
	struct gtrace_platform_data *pdata = comp->pdata;

	mutex_lock(&gtrace_mutex);

	if (pdata->bound_cpu >= 0 &&
	    per_cpu(gtrace_cpu_source_comp, pdata->bound_cpu) == comp) {
		per_cpu(gtrace_cpu_source_comp, pdata->bound_cpu) = NULL;
		gtrace_put_component(comp);
	}

	gtrace_cleanup_inconns(comp, NULL);
	gtrace_cleanup_inconns_from_outconns(comp);
	gtrace_release_outconns(pdata);
	device_unregister(&comp->dev);

	mutex_unlock(&gtrace_mutex);
}
EXPORT_SYMBOL_GPL(gtrace_unregister_component);

struct gtrace_path_node {
	struct list_head		head;
	struct gtrace_component		*comp;
	struct gtrace_connection	*conn;
};

struct gtrace_component *gtrace_path_source(struct gtrace_path *path)
{
	struct gtrace_path_node *node;

	node = list_first_entry(&path->comp_list, struct gtrace_path_node, head);
	return node->comp;
}
EXPORT_SYMBOL_GPL(gtrace_path_source);

struct gtrace_component *gtrace_path_sink(struct gtrace_path *path)
{
	struct gtrace_path_node *node;

	node = list_last_entry(&path->comp_list, struct gtrace_path_node, head);
	return node->comp;
}
EXPORT_SYMBOL_GPL(gtrace_path_sink);

static int gtrace_assign_trace_id(struct gtrace_path *path)
{
	const struct gtrace_driver *gtdrv;
	struct gtrace_component *comp;
	struct gtrace_path_node *node;
	int trace_id;

	list_for_each_entry(node, &path->comp_list, head) {
		comp = node->comp;
		device_lock(&comp->dev);
		gtdrv = to_gtrace_driver(comp->dev.driver);

		if (!gtdrv || !gtdrv->get_trace_id) {
			device_unlock(&comp->dev);
			continue;
		}

		trace_id = gtdrv->get_trace_id(comp, path->mode);
		device_unlock(&comp->dev);
		if (trace_id == -ENODATA)
			continue;
		if (trace_id < 0)
			return trace_id;

		path->trace_id = trace_id;
		return 0;
	}

	return 0;
}

static void gtrace_unassign_trace_id(struct gtrace_path *path)
{
	const struct gtrace_driver *gtdrv;
	struct gtrace_component *comp;
	struct gtrace_path_node *node;

	if (path->trace_id == GTRACE_INVALID_TRACE_ID)
		return;

	list_for_each_entry(node, &path->comp_list, head) {
		comp = node->comp;
		device_lock(&comp->dev);
		gtdrv = to_gtrace_driver(comp->dev.driver);

		if (!gtdrv || !gtdrv->put_trace_id) {
			device_unlock(&comp->dev);
			continue;
		}

		gtdrv->put_trace_id(comp, path->mode, path->trace_id);
		device_unlock(&comp->dev);
	}
}

static bool gtrace_path_ready(struct gtrace_path *path)
{
	struct gtrace_comp_priv *cpriv;
	struct gtrace_path_node *node;

	list_for_each_entry(node, &path->comp_list, head) {
		device_lock(&node->comp->dev);
		cpriv = to_gtrace_comp_priv(node->comp);
		if (!cpriv->ready) {
			device_unlock(&node->comp->dev);
			return false;
		}
		device_unlock(&node->comp->dev);
	}

	return true;
}

struct build_path_walk_priv {
	struct gtrace_path		*path;
	struct gtrace_component		*sink;
};

static int build_path_walk_fn(struct gtrace_component *comp, bool *stop,
			      struct gtrace_connection *stop_conn,
			      void *priv)
{
	struct build_path_walk_priv *ppriv = priv;
	struct gtrace_path *path = ppriv->path;
	struct gtrace_path_node *node;

	if ((!ppriv->sink && gtrace_is_sink(comp->pdata)) ||
	    (ppriv->sink && ppriv->sink == comp))
		*stop = true;

	if (*stop) {
		node = kzalloc_obj(*node);
		if (!node)
			return -ENOMEM;
		INIT_LIST_HEAD(&node->head);
		gtrace_get_component(comp);
		node->comp = comp;
		node->conn = stop_conn;
		list_add(&node->head, &path->comp_list);
	}

	return 0;
}

static void gtrace_release_path_nodes(struct gtrace_path *path)
{
	struct gtrace_path_node *node, *node1;

	list_for_each_entry_safe(node, node1, &path->comp_list, head) {
		list_del(&node->head);
		gtrace_put_component(node->comp);
		kfree(node);
	}
}

static int __gtrace_comp_start(struct gtrace_component *comp, pid_t owner)
{
	struct gtrace_comp_priv *cpriv = to_gtrace_comp_priv(comp);
	const struct gtrace_driver *gtdrv;
	unsigned long flags;
	int ret = 0;

	raw_spin_lock_irqsave(&cpriv->lock, flags);
	if (!cpriv->ready) {
		ret = -ENODEV;
		goto out;
	}

	gtdrv = to_gtrace_driver(comp->dev.driver);
	if (!gtdrv) {
		ret = -ENODEV;
		goto out;
	}

	if (cpriv->start_count) {
		if (cpriv->owner != owner) {
			ret = -EBUSY;
			goto out;
		}
	} else {
		if (gtdrv->start) {
			ret = gtdrv->start(comp);
			if (ret)
				goto out;
		}
		cpriv->owner = owner;
	}

	cpriv->start_count++;
out:
	raw_spin_unlock_irqrestore(&cpriv->lock, flags);
	return ret;
}

static int __gtrace_comp_stop(struct gtrace_component *comp)
{
	struct gtrace_comp_priv *cpriv = to_gtrace_comp_priv(comp);
	const struct gtrace_driver *gtdrv;
	unsigned long flags;
	int ret = 0;

	raw_spin_lock_irqsave(&cpriv->lock, flags);
	if (!cpriv->start_count) {
		ret = -EINVAL;
		goto out;
	}

	cpriv->start_count--;
	if (!cpriv->start_count) {
		if (!cpriv->ready) {
			ret = -ENODEV;
			goto out;
		}

		gtdrv = to_gtrace_driver(comp->dev.driver);
		if (!gtdrv) {
			ret = -ENODEV;
			goto out;
		}

		if (gtdrv->stop)
			ret = gtdrv->stop(comp);
	}
out:
	raw_spin_unlock_irqrestore(&cpriv->lock, flags);
	return ret;
}

int gtrace_path_start(struct gtrace_path *path)
{
	struct gtrace_path_node *node;
	int ret = 0;

	list_for_each_entry_reverse(node, &path->comp_list, head) {
		ret = __gtrace_comp_start(node->comp, path->owner);
		if (ret)
			break;
	}

	/* If a component failed to start, stop all the components that were started before it */
	if (ret)
		list_for_each_entry_continue(node, &path->comp_list, head)
			__gtrace_comp_stop(node->comp);

	return ret;
}
EXPORT_SYMBOL_GPL(gtrace_path_start);

int gtrace_path_stop(struct gtrace_path *path)
{
	struct gtrace_path_node *node;
	int ret = 0, err;

	list_for_each_entry(node, &path->comp_list, head) {
		err = __gtrace_comp_stop(node->comp);
		if (err && !ret)
			ret = err;
	}

	return ret;
}
EXPORT_SYMBOL_GPL(gtrace_path_stop);

int gtrace_path_copyto_auxbuf(struct gtrace_path *path,
			      struct gtrace_perf_auxbuf *buf,
			      size_t *size, u64 *aux_flags)
{
	struct gtrace_component *comp = gtrace_path_sink(path);
	struct gtrace_comp_priv *sink = to_gtrace_comp_priv(comp);
	const struct gtrace_driver *gtdrv;
	int ret = -EOPNOTSUPP;
	unsigned long flags;

	/*
	 * Copy only after every path using the sink has stopped; otherwise the
	 * hardware may overwrite data being copied, or the same data may be copied
	 * to aux buffer twice. The last path to stop does the copy. Holding the
	 * sink's lock also stops another path from starting the sink before copy
	 * completes.
	 */
	raw_spin_lock_irqsave(&sink->lock, flags);
	if (sink->start_count) {
		*size = 0;
		ret = 0;
		goto out;
	}

	if (!sink->ready) {
		ret = -ENODEV;
		goto out;
	}

	gtdrv = to_gtrace_driver(comp->dev.driver);
	if (gtdrv && gtdrv->copyto_auxbuf) {
		*size = gtdrv->copyto_auxbuf(comp, buf, *size, aux_flags);
		ret = 0;
	}
out:
	if (ret)
		*size = 0;
	raw_spin_unlock_irqrestore(&sink->lock, flags);
	return ret;
}
EXPORT_SYMBOL_GPL(gtrace_path_copyto_auxbuf);

struct gtrace_path *gtrace_create_path(struct gtrace_component *source,
				       struct gtrace_component *sink,
				       enum gtrace_component_mode mode)
{
	struct build_path_walk_priv priv;
	struct gtrace_path *path;
	int ret = 0;

	if (!source || mode >= GTRACE_COMPONENT_MODE_MAX) {
		ret = -EINVAL;
		goto err_out;
	}

	path = kzalloc(sizeof(*path), GFP_KERNEL);
	if (!path) {
		ret = -ENOMEM;
		goto err_out;
	}
	INIT_LIST_HEAD(&path->comp_list);
	path->mode = mode;
	path->trace_id = GTRACE_INVALID_TRACE_ID;

	priv.path = path;
	priv.sink = sink;
	ret = gtrace_walk_output_components(source, &priv, build_path_walk_fn);
	if (ret < 0)
		goto err_release_path_nodes;

	/* Before proceeding, check that a valid path was built. */
	if (list_empty(&path->comp_list)) {
		ret = -ENODEV;
		goto err_release_path_nodes;
	}

	if (!gtrace_path_ready(path)) {
		ret = -EOPNOTSUPP;
		goto err_release_path_nodes;
	}

	ret = gtrace_assign_trace_id(path);
	if (ret < 0)
		goto err_release_path_nodes;

	return path;

err_release_path_nodes:
	gtrace_release_path_nodes(path);
	kfree(path);
err_out:
	return ERR_PTR(ret);
}
EXPORT_SYMBOL_GPL(gtrace_create_path);

void gtrace_destroy_path(struct gtrace_path *path)
{
	gtrace_unassign_trace_id(path);
	gtrace_release_path_nodes(path);
	kfree(path);
}
EXPORT_SYMBOL_GPL(gtrace_destroy_path);

int __gtrace_register_driver(struct module *owner, struct gtrace_driver *gtdrv)
{
	gtdrv->driver.owner = owner;
	gtdrv->driver.bus = &gtrace_bustype;

	return driver_register(&gtdrv->driver);
}
EXPORT_SYMBOL_GPL(__gtrace_register_driver);

static int __init gtrace_init(void)
{
	int ret;

	gtrace_init_type_idx();

	ret = bus_register(&gtrace_bustype);
	if (ret)
		return ret;

	ret = gtrace_perf_init();
	if (ret) {
		bus_unregister(&gtrace_bustype);
		return ret;
	}

	return 0;
}

static void __exit gtrace_exit(void)
{
	gtrace_perf_exit();
	bus_unregister(&gtrace_bustype);
}

subsys_initcall(gtrace_init);
module_exit(gtrace_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Generic hardware trace (gtrace) framework core");
