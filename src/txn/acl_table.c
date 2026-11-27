#include <string.h>

#include "core/mem.h"
#include "txn/acl.h"

struct rr_acl_table {
	uint64_t version;
	rr_acl_rule_t *rules;
	size_t count;
	size_t cap;
};

rr_status_t rr_acl_table_create(rr_acl_table_t **out)
{
	rr_acl_table_t *t = RR_NEW(RR_MEM_TXN, rr_acl_table_t);

	if (t == NULL) {
		return RR_ERR_NOMEM;
	}

	*out = t;
	return RR_OK;
}

void rr_acl_table_destroy(rr_acl_table_t *t)
{
	if (t != NULL) {
		rr_free(t->rules);
		rr_free(t);
	}
}

uint64_t rr_acl_table_version(const rr_acl_table_t *t)
{
	return t->version;
}

size_t rr_acl_table_count(const rr_acl_table_t *t)
{
	return t->count;
}

const rr_acl_rule_t *rr_acl_table_rule(const rr_acl_table_t *t, size_t i)
{
	return i < t->count ? &t->rules[i] : NULL;
}

const rr_acl_rule_t *rr_acl_table_rules(const rr_acl_table_t *t)
{
	return t->rules;
}

static size_t find(const rr_acl_table_t *t, const rr_acl_rule_t *r)
{
	for (size_t i = 0; i < t->count; i++) {
		if (strcmp(t->rules[i].principal, r->principal) == 0 &&
		    strcmp(t->rules[i].topic, r->topic) == 0) {
			return i;
		}
	}

	return SIZE_MAX;
}

static rr_status_t reserve(rr_acl_table_t *t, size_t count)
{
	if (count <= t->cap) {
		return RR_OK;
	}

	size_t cap = t->cap == 0 ? 16u : t->cap * 2u;

	while (cap < count) {
		cap *= 2u;
	}

	if (cap > RR_ACL_RULES_MAX) {
		cap = RR_ACL_RULES_MAX;
	}

	rr_acl_rule_t *p = rr_realloc(RR_MEM_TXN, t->rules, cap * sizeof(*p));

	if (p == NULL) {
		return RR_ERR_NOMEM;
	}

	t->rules = p;
	t->cap = cap;
	return RR_OK;
}

rr_status_t rr_acl_table_load(rr_acl_table_t *t, uint64_t version, const rr_acl_rule_t *rules,
                              size_t count)
{
	if (count > RR_ACL_RULES_MAX || (count > 0 && rules == NULL)) {
		return RR_ERR_CORRUPT;
	}

	for (size_t i = 0; i < count; i++) {
		if (rr_acl_rule_check(&rules[i]) != RR_OK) {
			return RR_ERR_CORRUPT;
		}

		for (size_t j = 0; j < i; j++) {
			if (strcmp(rules[i].principal, rules[j].principal) == 0 &&
			    strcmp(rules[i].topic, rules[j].topic) == 0) {
				return RR_ERR_CORRUPT;
			}
		}
	}

	rr_status_t st = reserve(t, count);

	if (st != RR_OK) {
		return st;
	}

	if (count > 0) {
		memcpy(t->rules, rules, count * sizeof(*rules));
	}

	t->count = count;
	t->version = version;
	return RR_OK;
}

static rr_status_t add(rr_acl_table_t *t, const rr_acl_rule_t *r)
{
	size_t at = find(t, r);

	if (at != SIZE_MAX) {
		t->rules[at].actions = (uint8_t) (t->rules[at].actions | r->actions);
		return RR_OK;
	}

	if (t->count >= RR_ACL_RULES_MAX) {
		return RR_ERR_LIMIT;
	}

	rr_status_t st = reserve(t, t->count + 1u);

	if (st != RR_OK) {
		return st;
	}

	t->rules[t->count++] = *r;
	return RR_OK;
}

static rr_status_t remove_actions(rr_acl_table_t *t, const rr_acl_rule_t *r)
{
	size_t at = find(t, r);

	if (at == SIZE_MAX) {
		return RR_ERR_NOT_FOUND;
	}

	t->rules[at].actions = (uint8_t) (t->rules[at].actions & ~r->actions);

	if (t->rules[at].actions == 0) {
		memmove(&t->rules[at], &t->rules[at + 1u], (t->count - at - 1u) * sizeof(*t->rules));
		t->count--;
	}

	return RR_OK;
}

rr_status_t rr_acl_table_check(const rr_acl_table_t *t, const rr_acl_change_t *c)
{
	if ((c->op != RR_ACL_OP_ADD && c->op != RR_ACL_OP_REMOVE) ||
	    rr_acl_rule_check(&c->rule) != RR_OK) {
		return RR_ERR_INVALID;
	}

	if (c->expected_version != t->version) {
		return RR_ERR_CONFLICT;
	}

	bool known = find(t, &c->rule) != SIZE_MAX;

	if (c->op == RR_ACL_OP_REMOVE && !known) {
		return RR_ERR_NOT_FOUND;
	}

	if (c->op == RR_ACL_OP_ADD && !known && t->count >= RR_ACL_RULES_MAX) {
		return RR_ERR_LIMIT;
	}

	return RR_OK;
}

rr_status_t rr_acl_table_change(rr_acl_table_t *t, const rr_acl_change_t *c)
{
	rr_status_t st = rr_acl_table_check(t, c);

	if (st != RR_OK) {
		return st;
	}

	st = c->op == RR_ACL_OP_ADD ? add(t, &c->rule) : remove_actions(t, &c->rule);

	if (st == RR_OK) {
		t->version++;
	}

	return st;
}

bool rr_acl_table_allows(const rr_acl_table_t *t, const char *principal, const char *topic,
                         uint8_t action)
{
	for (size_t i = 0; i < t->count; i++) {
		const rr_acl_rule_t *r = &t->rules[i];

		if ((r->actions & action) == action && rr_acl_pattern_match(r->principal, principal) &&
		    rr_acl_pattern_match(r->topic, topic)) {
			return true;
		}
	}

	return false;
}

bool rr_acl_table_has_full_admin(const rr_acl_table_t *t)
{
	for (size_t i = 0; i < t->count; i++) {
		const rr_acl_rule_t *r = &t->rules[i];

		if ((r->actions & RR_ACL_ADMIN) != 0 && strcmp(r->topic, "*") == 0) {
			return true;
		}
	}

	return false;
}
