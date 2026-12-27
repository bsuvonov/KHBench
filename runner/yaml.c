#include "hb.h"
#include <math.h>
#include <yaml.h>

static Json *scalar(yaml_node_t *node)
{
    const char *s = (const char *)node->data.scalar.value;
    if (node->data.scalar.style == YAML_PLAIN_SCALAR_STYLE) {
        if (!g_ascii_strcasecmp(s, "true")) return json_true();
        if (!g_ascii_strcasecmp(s, "false")) return json_false();
        if (!*s || !strcmp(s, "~") || !g_ascii_strcasecmp(s, "null")) return json_null();
        char *end;
        errno = 0;
        Count n = g_ascii_strtoll(s, &end, 10);
        if (!*end && end != s && !errno) return json_integer(n);
        errno = 0;
        double d = g_ascii_strtod(s, &end);
        if (!*end && end != s && !errno && isfinite(d)) return json_real(d);
    }
    return json_stringn(s, node->data.scalar.length);
}

static Json *parse_node(yaml_document_t *doc, int index, unsigned depth)
{
    require(depth < 64, "recursive or excessively nested case YAML");
    yaml_node_t *n = yaml_document_get_node(doc, index);
    require(n != NULL, "missing YAML node");
    if (n->type == YAML_SCALAR_NODE) return scalar(n);
    if (n->type == YAML_SEQUENCE_NODE) {
        Json *a = json_array();
        for (int *i = n->data.sequence.items.start; i < n->data.sequence.items.top; i++)
            add(a, parse_node(doc, *i, depth + 1));
        return a;
    }
    require(n->type == YAML_MAPPING_NODE, "expected YAML mapping");
    Json *o = json_object();
    for (yaml_node_pair_t *p = n->data.mapping.pairs.start; p < n->data.mapping.pairs.top; p++) {
        yaml_node_t *key = yaml_document_get_node(doc, p->key);
        require(key && key->type == YAML_SCALAR_NODE, "expected a scalar YAML key");
        const char *s = (const char *)key->data.scalar.value;
        if (json_object_get(o, s)) fail("duplicate YAML key '%s'", s);
        put(o, s, parse_node(doc, p->value, depth + 1));
    }
    return o;
}

Json *parse_yaml(const char *data, size_t size)
{
    yaml_parser_t parser;
    yaml_document_t doc;
    require(yaml_parser_initialize(&parser), "initialize YAML parser");
    yaml_parser_set_input_string(&parser, (const unsigned char *)data, size);
    if (!yaml_parser_load(&parser, &doc))
        fail("YAML line %zu: %s", parser.problem_mark.line + 1, parser.problem);
    Json *value = parse_node(&doc, 1, 0);
    yaml_document_delete(&doc);
    require(yaml_parser_load(&parser, &doc) && !yaml_document_get_root_node(&doc), "expected one YAML document");
    yaml_document_delete(&doc);
    yaml_parser_delete(&parser);
    return value;
}

static int add_node(yaml_document_t *doc, const Json *v)
{
    if (json_is_object(v)) {
        int index = yaml_document_add_mapping(doc, NULL, YAML_BLOCK_MAPPING_STYLE);
        const char *key;
        Json *child;
        json_object_foreach((Json *)v, key, child) {
            int k = yaml_document_add_scalar(doc, NULL, (yaml_char_t *)key, -1, YAML_PLAIN_SCALAR_STYLE);
            require(yaml_document_append_mapping_pair(doc, index, k, add_node(doc, child)), "emit YAML mapping");
        }
        return index;
    }
    if (json_is_array(v)) {
        int index = yaml_document_add_sequence(doc, NULL, YAML_BLOCK_SEQUENCE_STYLE);
        size_t i;
        Json *child;
        json_array_foreach(v, i, child)
            require(yaml_document_append_sequence_item(doc, index, add_node(doc, child)), "emit YAML sequence");
        return index;
    }
    if (json_is_string(v))
        return yaml_document_add_scalar(doc, NULL, (yaml_char_t *)json_string_value(v), -1, YAML_SINGLE_QUOTED_SCALAR_STYLE);
    g_autofree char *text = json_dumps(v, JSON_ENCODE_ANY);
    require(text != NULL, "emit YAML scalar");
    return yaml_document_add_scalar(doc, NULL, (yaml_char_t *)text, -1, YAML_PLAIN_SCALAR_STYLE);
}

static int append_yaml(void *data, unsigned char *bytes, size_t count)
{
    g_string_append_len(data, (const char *)bytes, count);
    return 1;
}

char *dump_yaml(const Json *value)
{
    yaml_document_t doc;
    yaml_emitter_t emitter;
    require(yaml_document_initialize(&doc, NULL, NULL, NULL, 1, 1), "initialize YAML document");
    require(add_node(&doc, value) != 0, "construct case YAML");
    require(yaml_emitter_initialize(&emitter), "initialize YAML emitter");
    GString *text = g_string_new(NULL);
    yaml_emitter_set_output(&emitter, append_yaml, text);
    yaml_emitter_set_unicode(&emitter, 1);
    require(yaml_emitter_dump(&emitter, &doc), "write resolved YAML");
    yaml_emitter_delete(&emitter);
    return g_string_free(text,FALSE);
}

void save_plan(const Case *c)
{
    g_autofree char *text=dump_yaml(c->plan);
    g_autofree char *path = g_build_filename(c->dir, "resolved.yaml", NULL);
    write_text(path, text);
}
