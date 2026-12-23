// SPDX-License-Identifier: GPL-2.0-only

#include <linux/cred.h>
#include <linux/err.h>
#include <linux/overflow.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/string.h>

#include "internal.h"

struct resctrl_policy {
	struct list_head		list;
	struct kernfs_node		*kn;
	struct kernfs_node		*schemata;
	struct resctrl_policy_control	*controls;
	unsigned int			num_controls;
};

struct resctrl_group_policy {
	struct list_head		list;
	struct rdtgroup			*group;
	struct resctrl_policy		**selected;
	unsigned int			num_selected;
	bool				managed;
};

/* Protected by rdtgroup_mutex, with CPU hotplug excluded. */
static LIST_HEAD(resctrl_policies);
static LIST_HEAD(resctrl_policy_groups);
static const struct resctrl_policy_ops *policy_ops;
static bool policy_cleanup_failed;
static struct kernfs_node *policies_dir, *policy_groups_dir;

struct resctrl_direct_change {
	struct list_head	list;
	struct rdt_resource	*res;
	struct rdt_ctrl_domain	*domain;
	u32			closid;
	u32			old_value;
	u32			new_value;
	bool			attempted;
};

static bool resctrl_direct_policy_supports_domain(struct rdt_resource *r,
						  struct rdt_ctrl_domain *d)
{
	return r->alloc_capable;
}

static u32 resctrl_direct_policy_num_closid(void)
{
	struct resctrl_schema *s;
	u32 limit = U32_MAX;

	list_for_each_entry(s, &resctrl_schema_all, list)
		limit = min(limit, s->num_closid);
	return limit == U32_MAX ? 0 : limit;
}

static const struct resctrl_policy_control *
resctrl_direct_find_control(const struct resctrl_policy_control *controls,
			    unsigned int count, struct rdt_resource *r,
			    struct rdt_ctrl_domain *d)
{
	unsigned int i;

	for (i = 0; i < count; i++)
		if (controls[i].res == r && controls[i].domain_id == d->hdr.id)
			return &controls[i];
	return NULL;
}

static int resctrl_direct_policy_prepare(const struct resctrl_policy_update *update,
					 struct list_head *changes)
{
	struct resctrl_schema *s;

	list_for_each_entry(s, &resctrl_schema_all, list) {
		struct rdt_ctrl_domain *d;
		struct rdt_resource *r = s->res;

		list_for_each_entry_rcu(d, &r->ctrl_domains, hdr.list,
					lockdep_is_cpus_held()) {
			const struct resctrl_policy_control *control;
			struct resctrl_direct_change *change;
			u32 old, value;

			control = resctrl_direct_find_control(update->controls,
							      update->num_controls, r, d);
			value = control ? control->value :
				resctrl_arch_get_config(r, d, RESCTRL_RESERVED_CLOSID, CDP_NONE);
			old = resctrl_arch_get_config(r, d, update->closid, CDP_NONE);
			if (old == value)
				continue;

			change = kzalloc_obj(*change);
			if (!change)
				return -ENOMEM;
			change->res = r;
			change->domain = d;
			change->closid = update->closid;
			change->old_value = old;
			change->new_value = value;
			list_add_tail(&change->list, changes);
		}
	}
	return 0;
}

static int resctrl_direct_write(struct resctrl_direct_change *change, u32 value)
{
	struct resctrl_staged_config *staged = &change->domain->staged_config[CDP_NONE];
	struct resctrl_staged_config saved = *staged;
	int ret;

	/* Use the architecture's normal domain programming and CPU selection. */
	staged->new_ctrl = value;
	staged->have_new_ctrl = true;
	ret = resctrl_arch_update_domains(change->res, change->closid);
	*staged = saved;
	return ret;
}

static int resctrl_direct_policy_apply(const struct resctrl_policy_update *updates,
				       unsigned int count)
{
	struct resctrl_direct_change *change, *tmp;
	LIST_HEAD(changes);
	unsigned int i;
	int ret = 0;

	if (policy_cleanup_failed)
		return -EIO;

	for (i = 0; i < count; i++) {
		ret = resctrl_direct_policy_prepare(&updates[i], &changes);
		if (ret)
			goto free;
	}

	list_for_each_entry(change, &changes, list) {
		change->attempted = true;
		ret = resctrl_direct_write(change, change->new_value);
		if (ret)
			break;
	}

	if (ret) {
		list_for_each_entry_reverse(change, &changes, list)
			if (change->attempted &&
			    resctrl_direct_write(change, change->old_value))
				policy_cleanup_failed = true;
		if (policy_cleanup_failed)
			ret = -EIO;
	}
free:
	list_for_each_entry_safe(change, tmp, &changes, list) {
		list_del(&change->list);
		kfree(change);
	}
	return ret;
}

static int resctrl_direct_policy_init(u32 closid, bool private)
{
	const struct resctrl_policy_update update = { .closid = closid };

	if (policy_cleanup_failed)
		return -EIO;
	return private ? 0 : resctrl_direct_policy_apply(&update, 1);
}

static const struct resctrl_policy_ops resctrl_direct_policy_ops = {
	.supports_domain	= resctrl_direct_policy_supports_domain,
	.num_closid		= resctrl_direct_policy_num_closid,
	.init			= resctrl_direct_policy_init,
	.apply			= resctrl_direct_policy_apply,
};

bool resctrl_policy_active(void)
{
	return !!READ_ONCE(policy_ops);
}

bool resctrl_policy_broken(void)
{
	lockdep_assert_held(&rdtgroup_mutex);
	return policy_cleanup_failed;
}

bool resctrl_policy_managed(struct rdtgroup *group)
{
	return group->policy && group->policy->managed;
}

bool resctrl_policy_supports_domain(struct rdt_resource *r, struct rdt_ctrl_domain *d)
{
	return policy_ops &&
	       (policy_ops == &resctrl_direct_policy_ops || r->policy_ops == policy_ops) &&
	       policy_ops->supports_domain(r, d);
}

int resctrl_policy_get_config(struct resctrl_schema *s, struct rdt_ctrl_domain *d,
			      u32 closid, u32 *value)
{
	lockdep_assert_held(&rdtgroup_mutex);

	if (policy_ops && policy_ops == s->res->policy_ops && policy_ops->get_config)
		return policy_ops->get_config(s->res, d, closid, s->conf_type, value);

	*value = resctrl_arch_get_config(s->res, d, closid, s->conf_type);
	return 0;
}

u32 resctrl_policy_request_count(void)
{
	lockdep_assert_held(&rdtgroup_mutex);
	return policy_ops ? policy_ops->num_closid() : 0;
}

bool resctrl_policy_is_parent(struct kernfs_node *kn)
{
	return kn && kn == READ_ONCE(policies_dir);
}

bool resctrl_policy_is_group_parent(struct kernfs_node *kn)
{
	return kn && kn == READ_ONCE(policy_groups_dir);
}

static const struct resctrl_policy_ops *resctrl_find_policy_ops(void)
{
	struct resctrl_schema *s;
	struct rdt_ctrl_domain *d;
	bool direct = false;

	list_for_each_entry(s, &resctrl_schema_all, list) {
		const struct resctrl_policy_ops *ops = s->res->policy_ops;

		list_for_each_entry_rcu(d, &s->res->ctrl_domains, hdr.list,
					lockdep_is_cpus_held()) {
			if (ops && ops->supports_domain(s->res, d))
				return ops;
			direct |= resctrl_direct_policy_supports_domain(s->res, d);
		}
	}

	return direct ? &resctrl_direct_policy_ops : NULL;
}

int resctrl_policy_setup(struct kernfs_node *root)
{
	const struct resctrl_policy_ops *ops = resctrl_find_policy_ops();
	struct kernfs_node *groups, *policies;
	int ret;

	lockdep_assert_held(&rdtgroup_mutex);
	if (!ops)
		return -EOPNOTSUPP;

	policies = kernfs_create_dir(root, "policies", 0755, NULL);
	if (IS_ERR(policies))
		return PTR_ERR(policies);
	groups = kernfs_create_dir(root, "policy_groups", 0755, &rdtgroup_default);
	if (IS_ERR(groups)) {
		kernfs_remove(policies);
		return PTR_ERR(groups);
	}

	if (ops->enter) {
		ret = ops->enter();
		if (ret) {
			kernfs_remove(groups);
			kernfs_remove(policies);
			return ret;
		}
	}

	WRITE_ONCE(policy_ops, ops);
	WRITE_ONCE(policies_dir, policies);
	WRITE_ONCE(policy_groups_dir, groups);
	kernfs_activate(policies);
	kernfs_activate(groups);
	return 0;
}

int resctrl_policy_init_group(struct rdtgroup *group, bool managed)
{
	struct resctrl_group_policy *state;

	lockdep_assert_held(&rdtgroup_mutex);
	if (!policy_ops)
		return managed ? -EOPNOTSUPP : 0;

	state = kzalloc_obj(*state);
	if (!state)
		return -ENOMEM;

	state->group = group;
	state->managed = managed;
	group->policy = state;
	list_add_tail(&state->list, &resctrl_policy_groups);

	/* The mkdir failure path retires the request before it can be reused. */
	return policy_ops->init(group->closid, !managed);
}

int resctrl_policy_retire_group(struct rdtgroup *group)
{
	struct resctrl_group_policy *state = group->policy;
	int ret;

	lockdep_assert_held(&rdtgroup_mutex);
	if (!state)
		return 0;

	if (policy_ops->retire)
		ret = policy_ops->retire(group->closid, !state->managed);
	else
		ret = policy_cleanup_failed ? -EIO : 0;
	if (ret) {
		policy_cleanup_failed = true;
		rdt_last_cmd_printf("Request ID %u quarantined: %d\n",
				    group->closid, ret);
	}

	list_del(&state->list);
	kfree(state->selected);
	kfree(state);
	group->policy = NULL;
	return ret;
}

static bool resctrl_policy_selected(struct resctrl_group_policy *state,
				    struct resctrl_policy *policy)
{
	unsigned int i;

	for (i = 0; i < state->num_selected; i++)
		if (state->selected[i] == policy)
			return true;
	return false;
}

static struct resctrl_policy *resctrl_policy_find_name(const char *name)
{
	struct resctrl_policy *policy;

	list_for_each_entry(policy, &resctrl_policies, list)
		if (!strcmp(rdt_kn_name(policy->kn), name))
			return policy;
	return NULL;
}

static int resctrl_policy_control_cmp(const void *a, const void *b)
{
	const struct resctrl_policy_control *x = a;
	const struct resctrl_policy_control *y = b;

	if (x->res->rid != y->res->rid)
		return x->res->rid < y->res->rid ? -1 : 1;
	if (x->domain_id != y->domain_id)
		return x->domain_id < y->domain_id ? -1 : 1;
	return 0;
}

/*
 * Compose a prospective selection without modifying the stored policy or
 * group. An edited policy uses the pending controls during this operation.
 */
static int resctrl_policy_compose(struct resctrl_policy **selected,
				  unsigned int count,
				  const struct resctrl_policy *edited,
				  const struct resctrl_policy_control *pending,
				  unsigned int num_pending,
				  struct resctrl_policy_update *update)
{
	struct resctrl_policy_control *controls;
	unsigned int total = 0, pos = 0, i;

	for (i = 0; i < count; i++) {
		unsigned int n = selected[i] == edited ? num_pending : selected[i]->num_controls;

		if (check_add_overflow(total, n, &total))
			return -EOVERFLOW;
	}

	if (!total)
		return 0;

	controls = kcalloc(total, sizeof(*controls), GFP_KERNEL);
	if (!controls)
		return -ENOMEM;

	for (i = 0; i < count; i++) {
		struct resctrl_policy *policy = selected[i];
		const struct resctrl_policy_control *source = policy->controls;
		unsigned int n = policy->num_controls;

		if (policy == edited) {
			source = pending;
			n = num_pending;
		}
		if (n)
			memcpy(&controls[pos], source, n * sizeof(*controls));
		pos += n;
	}

	sort(controls, total, sizeof(*controls), resctrl_policy_control_cmp, NULL);
	for (i = 1; i < total; i++) {
		if (resctrl_policy_control_cmp(&controls[i - 1], &controls[i]))
			continue;
		rdt_last_cmd_printf("Policies overlap at %s:%u\n",
				    controls[i].res->name, controls[i].domain_id);
		kfree(controls);
		return -EINVAL;
	}

	update->controls = controls;
	update->num_controls = total;
	return 0;
}

static int resctrl_policy_apply(const struct resctrl_policy_update *updates,
				unsigned int groups)
{
	int ret = policy_ops->apply(updates, groups);

	if (ret == -ENOSPC)
		rdt_last_cmd_puts("No free hardware policy entries\n");
	return ret;
}

static int resctrl_policy_edit(struct resctrl_policy *policy,
			       const struct resctrl_policy_control *controls,
			       unsigned int count)
{
	struct resctrl_policy_update *updates;
	struct resctrl_group_policy *state;
	unsigned int groups = 0, i = 0;
	int ret;

	list_for_each_entry(state, &resctrl_policy_groups, list)
		if (resctrl_policy_selected(state, policy))
			groups++;

	if (!groups)
		return 0;

	updates = kcalloc(groups, sizeof(*updates), GFP_KERNEL);
	if (!updates)
		return -ENOMEM;

	list_for_each_entry(state, &resctrl_policy_groups, list) {
		if (!resctrl_policy_selected(state, policy))
			continue;
		updates[i].closid = state->group->closid;
		ret = resctrl_policy_compose(state->selected, state->num_selected,
					     policy, controls, count, &updates[i]);
		if (ret)
			goto out;
		i++;
	}

	ret = resctrl_policy_apply(updates, groups);
out:
	while (i)
		kfree(updates[--i].controls);
	kfree(updates);
	return ret;
}

static int resctrl_policy_add_control(struct resctrl_schema *schema, char *entry,
				      struct resctrl_policy_control **controls,
				      unsigned int *count)
{
	struct resctrl_policy_control *next;
	struct resctrl_policy_control control = { .res = schema->res };
	struct rdt_domain_hdr *hdr;
	struct rdt_ctrl_domain *d;
	char *domain = strsep(&entry, "=");
	unsigned int i;
	int ret;

	if (!entry || kstrtou32(domain, 10, &control.domain_id)) {
		rdt_last_cmd_puts("Invalid domain entry\n");
		return -EINVAL;
	}

	hdr = resctrl_find_domain(&schema->res->ctrl_domains, control.domain_id, NULL);
	if (!hdr) {
		rdt_last_cmd_printf("Unknown domain %u\n", control.domain_id);
		return -ENOENT;
	}
	d = container_of(hdr, struct rdt_ctrl_domain, hdr);
	if (!resctrl_policy_supports_domain(schema->res, d)) {
		rdt_last_cmd_printf("Domain %u is not supported by policies\n",
				    control.domain_id);
		return -EOPNOTSUPP;
	}

	ret = resctrl_policy_parse_value(schema->res, strim(entry), &control.value);
	if (ret)
		return ret;

	for (i = 0; i < *count; i++) {
		if (resctrl_policy_control_cmp(&(*controls)[i], &control))
			continue;
		rdt_last_cmd_printf("Duplicate domain %u\n", control.domain_id);
		return -EINVAL;
	}

	next = krealloc_array(*controls, *count + 1, sizeof(*next), GFP_KERNEL);
	if (!next)
		return -ENOMEM;
	next[(*count)++] = control;
	*controls = next;
	return 0;
}

static int resctrl_policy_parse_line(char *line, struct resctrl_policy_control **controls,
				     unsigned int *count)
{
	char *name = strim(strsep(&line, ":"));
	struct resctrl_schema *s;
	char *entry;
	int ret;

	if (!line || !*line) {
		rdt_last_cmd_puts("Missing ':'\n");
		return -EINVAL;
	}

	list_for_each_entry(s, &resctrl_schema_all, list) {
		if (strcmp(s->name, name))
			continue;
		while (line && *line) {
			entry = strsep(&line, ";");
			ret = resctrl_policy_add_control(s, entry, controls, count);
			if (ret)
				return ret;
		}
		return 0;
	}

	rdt_last_cmd_printf("Unknown or unsupported resource name '%s'\n", name);
	return -EINVAL;
}

static struct resctrl_policy *resctrl_policy_find_node(struct kernfs_node *kn)
{
	struct resctrl_policy *policy;

	list_for_each_entry(policy, &resctrl_policies, list)
		if (policy->kn == kn || policy->schemata == kn)
			return policy;
	return NULL;
}

static int resctrl_policy_merge_controls(const struct resctrl_policy *policy,
					 struct resctrl_policy_control **controls,
					 unsigned int *count)
{
	struct resctrl_policy_control *next;
	unsigned int i, j, size;
	unsigned int written = *count;

	if (check_add_overflow(written, policy->num_controls, &size))
		return -EOVERFLOW;
	if (!policy->num_controls)
		return 0;

	next = krealloc_array(*controls, size, sizeof(*next), GFP_KERNEL);
	if (!next)
		return -ENOMEM;

	for (i = 0; i < policy->num_controls; i++) {
		const struct resctrl_policy_control *control = &policy->controls[i];

		for (j = 0; j < written; j++)
			if (!resctrl_policy_control_cmp(&next[j], control))
				break;
		if (j == written)
			next[(*count)++] = *control;
	}
	*controls = next;
	return 0;
}

static ssize_t resctrl_policy_schemata_write(struct kernfs_open_file *of,
					     char *buf, size_t nbytes, loff_t off)
{
	struct resctrl_policy_control *controls = NULL;
	struct resctrl_policy *policy;
	unsigned int count = 0;
	char *line;
	int ret = -EINVAL;

	if (!info_kn_lock(of->kn))
		return -ENOENT;

	policy = resctrl_policy_find_node(of->kn);
	if (!policy) {
		ret = -ENOENT;
		goto out;
	}
	rdt_last_cmd_clear();
	if (!nbytes || buf[nbytes - 1] != '\n' || memchr(buf, '\0', nbytes - 1)) {
		rdt_last_cmd_puts("schemata: Invalid input\n");
		goto out;
	}
	buf[nbytes - 1] = '\0';

	while ((line = strsep(&buf, "\n"))) {
		ret = resctrl_policy_parse_line(line, &controls, &count);
		if (ret)
			goto out;
	}

	ret = resctrl_policy_merge_controls(policy, &controls, &count);
	if (ret)
		goto out;

	ret = resctrl_policy_edit(policy, controls, count);
	if (!ret) {
		kfree(policy->controls);
		policy->controls = controls;
		policy->num_controls = count;
		controls = NULL;
	}

out:
	kfree(controls);
	info_kn_unlock(of->kn);
	return ret ?: nbytes;
}

static int resctrl_policy_schemata_show(struct seq_file *seq, void *v)
{
	struct kernfs_open_file *of = seq->private;
	struct resctrl_policy *policy;
	struct resctrl_schema *s;
	unsigned int i;
	int ret = 0;

	if (!info_kn_lock(of->kn))
		return -ENOENT;
	policy = resctrl_policy_find_node(of->kn);
	if (!policy) {
		ret = -ENOENT;
		goto out;
	}

	list_for_each_entry(s, &resctrl_schema_all, list) {
		bool first = true;

		for (i = 0; i < policy->num_controls; i++) {
			const struct resctrl_policy_control *control = &policy->controls[i];

			if (control->res != s->res)
				continue;
			if (first)
				seq_printf(seq, "%s:", s->name);
			else
				seq_putc(seq, ';');
			seq_printf(seq, s->fmt_str, control->domain_id, control->value);
			first = false;
		}
		if (!first)
			seq_putc(seq, '\n');
	}
out:
	info_kn_unlock(of->kn);
	return ret;
}

static const struct kernfs_ops policy_schemata_ops = {
	.atomic_write_len	= PAGE_SIZE,
	.seq_show		= resctrl_policy_schemata_show,
	.write			= resctrl_policy_schemata_write,
};

int resctrl_policy_mkdir(struct kernfs_node *parent, const char *name, umode_t mode)
{
	struct resctrl_policy *policy = NULL;
	int ret = -EINVAL;

	if (!info_kn_lock(parent))
		return -ENOENT;
	rdt_last_cmd_clear();
	if (parent != policies_dir || !strcmp(name, "default") ||
	    strpbrk(name, " \t\r\n"))
		goto out;

	policy = kzalloc_obj(*policy);
	if (!policy) {
		ret = -ENOMEM;
		goto out;
	}

	policy->kn = kernfs_create_dir(parent, name, mode, NULL);
	if (IS_ERR(policy->kn)) {
		ret = PTR_ERR(policy->kn);
		goto out;
	}

	policy->schemata = __kernfs_create_file(policy->kn, "schemata", 0644,
						current_fsuid(), current_fsgid(), 0,
						&policy_schemata_ops, NULL, NULL, NULL);
	if (IS_ERR(policy->schemata)) {
		ret = PTR_ERR(policy->schemata);
		goto remove;
	}
	ret = rdtgroup_kn_set_ugid(policy->kn);
	if (ret)
		goto remove;

	list_add_tail(&policy->list, &resctrl_policies);
	kernfs_activate(policy->kn);
	policy = NULL;
	goto out;

remove:
	kernfs_remove(policy->kn);
out:
	kfree(policy);
	info_kn_unlock(parent);
	return ret;
}

static void resctrl_policy_remove(struct resctrl_policy *policy)
{
	list_del(&policy->list);
	kernfs_remove(policy->kn);
	kfree(policy->controls);
	kfree(policy);
}

int resctrl_policy_rmdir(struct kernfs_node *kn)
{
	struct resctrl_group_policy *state;
	struct resctrl_policy *policy;
	int ret = -ENOENT;

	kernfs_get(kn);
	if (!info_kn_lock(kn))
		goto put;
	rdt_last_cmd_clear();
	policy = resctrl_policy_find_node(kn);
	if (!policy)
		goto out;

	list_for_each_entry(state, &resctrl_policy_groups, list) {
		if (resctrl_policy_selected(state, policy)) {
			ret = -EBUSY;
			goto out;
		}
	}

	resctrl_policy_remove(policy);
	ret = 0;
out:
	info_kn_unlock(kn);
put:
	kernfs_put(kn);
	return ret;
}

static ssize_t resctrl_group_policy_write(struct kernfs_open_file *of,
					  char *buf, size_t nbytes, loff_t off)
{
	struct resctrl_policy **selected = NULL;
	struct rdtgroup *group = rdtgroup_kn_lock_live(of->kn);
	struct resctrl_policy_update update = {};
	struct resctrl_group_policy *state;
	unsigned int count = 0;
	char *name;
	int ret = -EINVAL;

	if (!group || !resctrl_policy_managed(group)) {
		ret = -ENOENT;
		goto out;
	}
	rdt_last_cmd_clear();
	if (!nbytes || buf[nbytes - 1] != '\n' || memchr(buf, '\0', nbytes - 1))
		goto out;
	buf[nbytes - 1] = '\0';
	buf = strim(buf);
	if (!*buf)
		goto out;
	if (!strcmp(buf, "default"))
		buf = NULL;

	while ((name = strsep(&buf, " \t"))) {
		struct resctrl_policy **next;
		struct resctrl_policy *policy;

		if (!*name)
			continue;
		policy = resctrl_policy_find_name(name);
		if (!policy || !policy->num_controls) {
			rdt_last_cmd_printf("Policy %s has no configured controls\n", name);
			ret = -ENOENT;
			goto out;
		}
		next = krealloc_array(selected, count + 1, sizeof(*next), GFP_KERNEL);
		if (!next) {
			ret = -ENOMEM;
			goto out;
		}
		selected = next;
		selected[count++] = policy;
	}

	update.closid = group->closid;
	ret = resctrl_policy_compose(selected, count, NULL, NULL, 0, &update);
	if (ret)
		goto out;
	ret = resctrl_policy_apply(&update, 1);
	kfree(update.controls);
	if (!ret) {
		state = group->policy;
		kfree(state->selected);
		state->selected = selected;
		state->num_selected = count;
		selected = NULL;
	}

out:
	kfree(selected);
	rdtgroup_kn_unlock(of->kn);
	return ret ?: nbytes;
}

static int resctrl_group_policy_show(struct seq_file *seq, void *v)
{
	struct kernfs_open_file *of = seq->private;
	struct rdtgroup *group = rdtgroup_kn_lock_live(of->kn);
	struct resctrl_group_policy *state;
	unsigned int i;
	int ret = -ENOENT;

	if (!group || !resctrl_policy_managed(group))
		goto out;
	state = group->policy;
	for (i = 0; i < state->num_selected; i++)
		seq_printf(seq, "%s%s", i ? " " : "", rdt_kn_name(state->selected[i]->kn));
	if (!state->num_selected)
		seq_puts(seq, "default");
	seq_putc(seq, '\n');
	ret = 0;
out:
	rdtgroup_kn_unlock(of->kn);
	return ret;
}

static const struct kernfs_ops group_policy_ops = {
	.atomic_write_len	= PAGE_SIZE,
	.seq_show		= resctrl_group_policy_show,
	.write			= resctrl_group_policy_write,
};

int resctrl_policy_add_group_files(struct rdtgroup *group)
{
	struct kernfs_node *kn;

	if (!resctrl_policy_managed(group))
		return 0;
	kn = __kernfs_create_file(group->kn, "policy", 0644,
				  current_fsuid(), current_fsgid(), 0,
				  &group_policy_ops, NULL, NULL, NULL);
	return PTR_ERR_OR_ZERO(kn);
}

static int resctrl_policy_request_show(struct seq_file *seq, void *v)
{
	struct kernfs_open_file *of = seq->private;

	if (!info_kn_lock(of->kn))
		return -ENOENT;
	seq_printf(seq, "%u\n", resctrl_policy_request_count());
	info_kn_unlock(of->kn);
	return 0;
}

static const struct kernfs_ops policy_request_ops = {
	.seq_show	= resctrl_policy_request_show,
};

int resctrl_policy_add_info(struct kernfs_node *info)
{
	struct kernfs_node *kn;

	if (!policy_ops)
		return 0;
	kn = __kernfs_create_file(info, "num_request_ids", 0444,
				  GLOBAL_ROOT_UID, GLOBAL_ROOT_GID, 0,
				  &policy_request_ops, NULL, NULL, NULL);
	if (IS_ERR(kn))
		return PTR_ERR(kn);
	kernfs_activate(kn);
	return 0;
}

int resctrl_policy_online_domain(struct rdt_resource *r, struct rdt_ctrl_domain *d)
{
	struct resctrl_group_policy *state;
	u32 default_value;
	int ret = 0;

	lockdep_assert_held(&rdtgroup_mutex);
	if (policy_ops != &resctrl_direct_policy_ops || !r->alloc_capable)
		return 0;
	if (policy_cleanup_failed)
		return -EIO;

	/* The architecture calls this while bringing up the domain's first CPU. */
	migrate_disable();
	if (!cpumask_test_cpu(smp_processor_id(), &d->hdr.cpu_mask)) {
		ret = -EINVAL;
		goto out;
	}

	default_value = resctrl_arch_get_config(r, d, RESCTRL_RESERVED_CLOSID, CDP_NONE);
	list_for_each_entry(state, &resctrl_policy_groups, list) {
		u32 value = default_value;
		unsigned int i;

		if (!state->managed)
			continue;
		for (i = 0; i < state->num_selected; i++) {
			struct resctrl_policy *policy = state->selected[i];
			const struct resctrl_policy_control *control;

			control = resctrl_direct_find_control(policy->controls,
							      policy->num_controls, r, d);
			if (control) {
				value = control->value;
				break;
			}
		}
		ret = resctrl_arch_update_one(r, d, state->group->closid, CDP_NONE, value);
		if (ret)
			break;
	}
out:
	migrate_enable();
	return ret;
}

void resctrl_policy_teardown(void)
{
	struct resctrl_policy *policy, *tmp;

	lockdep_assert_held(&rdtgroup_mutex);
	if (!policy_ops)
		return;

	list_for_each_entry_safe(policy, tmp, &resctrl_policies, list)
		resctrl_policy_remove(policy);
	if (policy_ops->leave && policy_ops->leave())
		policy_cleanup_failed = true;
	if (policy_cleanup_failed && policy_ops->disable)
		policy_ops->disable();
	kernfs_remove(policy_groups_dir);
	kernfs_remove(policies_dir);
	WRITE_ONCE(policy_groups_dir, NULL);
	WRITE_ONCE(policies_dir, NULL);
	WRITE_ONCE(policy_ops, NULL);
}

#ifdef CONFIG_RESCTRL_FS_KUNIT_TEST
#include "policy_test.c"
#endif
