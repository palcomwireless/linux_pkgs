/*
 * PWL Linux service packages
 * Copyright (C) 2026 Palcom International Corporation
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or (at
 * your option) any later version.
 *
 * This program is distributed in the hope that it will be useful, but
 * WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the GNU
 * General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, see <http://www.gnu.org/licenses>.
 */

/* The libxml2 subset pwl_fwupdate uses, on GMarkup. See pwl_xml.h. */

#include <string.h>
#include "pwl_xml.h"
#include "log.h"

/* ------------------------------------------------------------------ */
/* tree                                                                */

static xmlNode *node_new(xmlDoc *doc, xmlElementType type, const char *name) {
    xmlNode *n = g_new0(xmlNode, 1);
    n->type = type;
    n->name = (xmlChar *)g_strdup(name);
    n->doc = doc;
    return n;
}

static void node_append(xmlNode *parent, xmlNode *child) {
    child->parent = parent;
    if (parent->last)
        parent->last->next = child;
    else
        parent->children = child;
    parent->last = child;
}

static void node_free(xmlNode *n) {
    while (n) {
        xmlNode *next = n->next;
        node_free(n->children);
        for (xmlAttr *a = n->properties; a;) {
            xmlAttr *an = a->next;
            g_free(a->name);
            g_free(a->value);
            g_free(a);
            a = an;
        }
        g_free(n->name);
        g_free(n->content);
        g_free(n);
        n = next;
    }
}

/* ------------------------------------------------------------------ */
/* parsing                                                             */

typedef struct {
    xmlDoc *doc;
    GQueue stack;               /* open elements, innermost first */
} ParseState;

/* XML attribute value normalization: tab, LF and CR become spaces. Line
 * ends were already turned into LF for the whole document. */
static xmlChar *attr_value(const char *v) {
    char *s = g_strdup(v);
    for (char *p = s; *p; p++)
        if (*p == '\t' || *p == '\n' || *p == '\r')
            *p = ' ';
    return (xmlChar *)s;
}

static void on_start(GMarkupParseContext *ctx, const gchar *name,
                     const gchar **attr_names, const gchar **attr_values,
                     gpointer user_data, GError **error) {
    ParseState *st = user_data;
    xmlNode *n = node_new(st->doc, XML_ELEMENT_NODE, name);
    xmlAttr *last = NULL;
    for (int i = 0; attr_names[i]; i++) {
        xmlAttr *a = g_new0(xmlAttr, 1);
        a->name = (xmlChar *)g_strdup(attr_names[i]);
        a->value = attr_value(attr_values[i]);
        if (last) last->next = a; else n->properties = a;
        last = a;
    }
    xmlNode *parent = g_queue_peek_head(&st->stack);
    if (parent) {
        node_append(parent, n);
    } else if (st->doc->root == NULL) {
        st->doc->root = n;
    } else {
        node_free(n);
        g_set_error(error, G_MARKUP_ERROR, G_MARKUP_ERROR_INVALID_CONTENT,
                    "more than one root element");
        return;
    }
    g_queue_push_head(&st->stack, n);
}

static void on_end(GMarkupParseContext *ctx, const gchar *name,
                   gpointer user_data, GError **error) {
    ParseState *st = user_data;
    g_queue_pop_head(&st->stack);
}

static void add_text(ParseState *st, const gchar *text, gsize len) {
    xmlNode *parent = g_queue_peek_head(&st->stack);
    if (!parent || len == 0)
        return;                 /* text outside the root element: libxml2 drops it too */
    xmlNode *last = parent->last;
    if (last && last->type == XML_TEXT_NODE) {
        xmlChar *joined = (xmlChar *)g_strdup_printf("%s%.*s", (char *)last->content, (int)len, text);
        g_free(last->content);
        last->content = joined;
        return;
    }
    xmlNode *t = node_new(st->doc, XML_TEXT_NODE, "text");
    t->content = (xmlChar *)g_strndup(text, len);
    node_append(parent, t);
}

static void on_text(GMarkupParseContext *ctx, const gchar *text, gsize len,
                    gpointer user_data, GError **error) {
    add_text(user_data, text, len);
}

/* Comments, the XML declaration, DOCTYPE and processing instructions come
 * here unparsed. Comments become comment nodes where libxml2 puts them:
 * inside an element, or after the root element as its next siblings
 * (comments before the root are not reachable from it there either). The
 * rest pwl_fwupdate never looks at. CDATA comes as text
 * (G_MARKUP_TREAT_CDATA_AS_TEXT), which gives the same strings through
 * xmlNodeListGetString() as libxml2's CDATA nodes. */
static void on_passthrough(GMarkupParseContext *ctx, const gchar *text, gsize len,
                           gpointer user_data, GError **error) {
    ParseState *st = user_data;
    if (len < 7 || strncmp(text, "<!--", 4) != 0 || strncmp(text + len - 3, "-->", 3) != 0)
        return;
    xmlNode *parent = g_queue_peek_head(&st->stack);
    if (!parent && !st->doc->root)
        return;
    xmlNode *c = node_new(st->doc, XML_COMMENT_NODE, "comment");
    c->content = (xmlChar *)g_strndup(text + 4, len - 7);
    if (parent) {
        node_append(parent, c);
    } else {
        xmlNode *last = st->doc->root;
        while (last->next) last = last->next;
        last->next = c;
    }
}

static const GMarkupParser parser = {
    on_start, on_end, on_text, on_passthrough, NULL
};

xmlDocPtr xmlReadFile(const char *filename, const char *encoding, int options) {
    gchar *raw = NULL;
    gsize raw_len = 0;
    GError *err = NULL;

    if (!g_file_get_contents(filename, &raw, &raw_len, &err)) {
        PWL_LOG_ERR("pwl_xml: %s", err->message);
        g_error_free(err);
        return NULL;
    }

    /* Skip a UTF-8 BOM; turn CRLF and lone CR into LF, as an XML parser
     * must before anything else. */
    const gchar *in = raw;
    gsize in_len = raw_len;
    if (in_len >= 3 && (guchar)in[0] == 0xEF && (guchar)in[1] == 0xBB && (guchar)in[2] == 0xBF) {
        in += 3;
        in_len -= 3;
    }
    gchar *buf = g_malloc(in_len + 1);
    gsize n = 0;
    for (gsize i = 0; i < in_len; i++) {
        if (in[i] == '\r') {
            buf[n++] = '\n';
            if (i + 1 < in_len && in[i + 1] == '\n')
                i++;
        } else {
            buf[n++] = in[i];
        }
    }
    buf[n] = '\0';
    g_free(raw);

    ParseState st = { g_new0(xmlDoc, 1), G_QUEUE_INIT };
    GMarkupParseContext *ctx = g_markup_parse_context_new(
        &parser, G_MARKUP_TREAT_CDATA_AS_TEXT | G_MARKUP_PREFIX_ERROR_POSITION, &st, NULL);
    gboolean ok = g_markup_parse_context_parse(ctx, buf, n, &err) &&
                  g_markup_parse_context_end_parse(ctx, &err);
    g_markup_parse_context_free(ctx);
    g_queue_clear(&st.stack);
    g_free(buf);

    if (!ok || st.doc->root == NULL) {
        PWL_LOG_ERR("pwl_xml: %s: %s", filename, err ? err->message : "no root element");
        if (err) g_error_free(err);
        xmlFreeDoc(st.doc);
        return NULL;
    }
    return st.doc;
}

void xmlFreeDoc(xmlDocPtr doc) {
    if (!doc) return;
    node_free(doc->root);
    g_free(doc);
}

xmlNodePtr xmlDocGetRootElement(xmlDocPtr doc) {
    return doc ? doc->root : NULL;
}

xmlChar *xmlGetProp(const xmlNode *node, const xmlChar *name) {
    if (!node || !name || node->type != XML_ELEMENT_NODE)
        return NULL;
    for (xmlAttr *a = node->properties; a; a = a->next)
        if (strcmp((char *)a->name, (char *)name) == 0)
            return (xmlChar *)g_strdup((char *)a->value);
    return NULL;
}

/* Concatenate the text nodes of a sibling list (not their descendants);
 * NULL when there is none -- what libxml2 returns. */
xmlChar *xmlNodeListGetString(xmlDocPtr doc, const xmlNode *list, int inLine) {
    GString *s = NULL;
    for (const xmlNode *n = list; n; n = n->next) {
        if (n->type == XML_TEXT_NODE && n->content) {
            if (!s) s = g_string_new(NULL);
            g_string_append(s, (char *)n->content);
        }
    }
    if (!s)
        return NULL;
    /* Copy, then free the GString whole. g_string_free(s, FALSE) would do
     * it in one call, but GLib 2.76+ headers turn that call into
     * g_string_free_and_steal(), which the GLib 2.72 of 22.04 does not
     * have: built on a newer host, pwl_fwupdate would not start there. */
    xmlChar *text = (xmlChar *)g_strdup(s->str);
    g_string_free(s, TRUE);
    return text;
}

int xmlStrcmp(const xmlChar *a, const xmlChar *b) {
    if (a == b) return 0;
    if (!a) return -1;
    if (!b) return 1;
    return strcmp((const char *)a, (const char *)b);
}

void xmlFree(void *mem) {
    g_free(mem);
}

/* ------------------------------------------------------------------ */
/* XPath subset                                                        */

xmlXPathContextPtr xmlXPathNewContext(xmlDocPtr doc) {
    if (!doc) return NULL;
    xmlXPathContext *ctx = g_new0(xmlXPathContext, 1);
    ctx->doc = doc;
    return ctx;
}

void xmlXPathFreeContext(xmlXPathContextPtr ctx) {
    g_free(ctx);
}

typedef struct {
    char *name;
    char *attr;                 /* NULL: no predicate */
    char *value;
} Step;

static void step_clear(Step *s) {
    g_clear_pointer(&s->name, g_free);
    g_clear_pointer(&s->attr, g_free);
    g_clear_pointer(&s->value, g_free);
}

/* Split "a/b[@x='1/2']/c" into its steps. A '/' inside a quoted predicate
 * value belongs to the value, not to the path. */
static gchar **split_steps(const char *path) {
    GPtrArray *parts = g_ptr_array_new();
    const char *start = path;
    char quote = 0;
    for (const char *p = path;; p++) {
        if (quote) {
            if (*p == quote) quote = 0;
            else if (!*p) break;
            continue;
        }
        if (*p == '\'' || *p == '"') {
            quote = *p;
        } else if (*p == '/' || !*p) {
            g_ptr_array_add(parts, g_strndup(start, p - start));
            if (!*p) break;
            start = p + 1;
        }
    }
    if (quote) {                /* unterminated quote: not a path we read */
        g_ptr_array_set_free_func(parts, g_free);
        g_ptr_array_free(parts, TRUE);
        return NULL;
    }
    g_ptr_array_add(parts, NULL);
    return (gchar **)g_ptr_array_free(parts, FALSE);
}

/* An element or attribute name as the package XML spells them: letters,
 * digits, '_', '-', '.' and ':'. Anything else in a step is XPath this
 * subset does not read ("a/b", "*", "text()", "@id", ".", "..",
 * "child::a", "$v", "x!=", ...), so the query fails and is logged rather
 * than matching nothing. */
static gboolean is_plain_name(const char *s) {
    if (!*s || strcmp(s, ".") == 0 || strcmp(s, "..") == 0 || strstr(s, "::"))
        return FALSE;
    for (const char *p = s; *p; p++)
        if (!g_ascii_isalnum(*p) && *p != '_' && *p != '-' && *p != '.' && *p != ':')
            return FALSE;
    return TRUE;
}

/* name  or  name[@attr='value']  (single or double quotes) */
static gboolean parse_step(const char *text, Step *out) {
    memset(out, 0, sizeof(*out));
    const char *br = strchr(text, '[');
    if (!br) {
        if (!is_plain_name(text))
            return FALSE;
        out->name = g_strdup(text);
        return TRUE;
    }
    gsize tlen = strlen(text);
    if (br == text || text[tlen - 1] != ']' || br[1] != '@')
        return FALSE;
    const char *eq = strchr(br, '=');
    if (!eq || eq == br + 2)
        return FALSE;
    char q = eq[1];
    if (q != '\'' && q != '"')
        return FALSE;
    const char *vend = strchr(eq + 2, q);
    if (!vend || vend != text + tlen - 2)
        return FALSE;
    out->name = g_strndup(text, br - text);
    out->attr = g_strndup(br + 2, eq - (br + 2));
    out->value = g_strndup(eq + 2, vend - (eq + 2));
    if (!is_plain_name(out->name) || !is_plain_name(out->attr)) {
        step_clear(out);
        return FALSE;
    }
    return TRUE;
}

static gboolean step_matches(const xmlNode *n, const Step *s) {
    if (n->type != XML_ELEMENT_NODE || strcmp((char *)n->name, s->name) != 0)
        return FALSE;
    if (!s->attr)
        return TRUE;
    for (xmlAttr *a = n->properties; a; a = a->next)
        if (strcmp((char *)a->name, s->attr) == 0)
            return strcmp((char *)a->value, s->value) == 0;
    return FALSE;
}

/* every element named `name` below and including n, in document order */
static void collect_descendants(xmlNode *n, const char *name, GPtrArray *out) {
    for (; n; n = n->next) {
        if (n->type == XML_ELEMENT_NODE && strcmp((char *)n->name, name) == 0)
            g_ptr_array_add(out, n);
        collect_descendants(n->children, name, out);
    }
}

static xmlXPathObjectPtr make_result(GPtrArray *nodes) {
    xmlXPathObject *obj = g_new0(xmlXPathObject, 1);
    obj->nodesetval = g_new0(xmlNodeSet, 1);
    obj->nodesetval->nodeNr = nodes->len;
    obj->nodesetval->nodeTab = (xmlNodePtr *)g_ptr_array_free(nodes, nodes->len == 0);
    return obj;
}

xmlXPathObjectPtr xmlXPathEvalExpression(const xmlChar *expr, xmlXPathContextPtr ctx) {
    const char *x = (const char *)expr;
    if (!ctx || !ctx->doc || !x)
        return NULL;

    /* //name */
    if (strncmp(x, "//", 2) == 0) {
        Step s;
        if (!parse_step(x + 2, &s) || s.attr) {
            step_clear(&s);
            PWL_LOG_ERR("pwl_xml: unsupported XPath: %s", x);
            return NULL;
        }
        GPtrArray *out = g_ptr_array_new();
        collect_descendants(ctx->doc->root, s.name, out);
        step_clear(&s);
        return make_result(out);
    }

    /* /step/step/... */
    if (x[0] != '/') {
        PWL_LOG_ERR("pwl_xml: unsupported XPath: %s", x);
        return NULL;
    }
    gchar **parts = split_steps(x + 1);
    if (!parts) {
        PWL_LOG_ERR("pwl_xml: unsupported XPath: %s", x);
        return NULL;
    }
    GPtrArray *cur = g_ptr_array_new();
    gboolean ok = TRUE;
    for (int i = 0; parts[i] && ok; i++) {
        Step s;
        if (!parse_step(parts[i], &s)) {
            ok = FALSE;
            break;
        }
        GPtrArray *next = g_ptr_array_new();
        if (i == 0) {
            if (step_matches(ctx->doc->root, &s))
                g_ptr_array_add(next, ctx->doc->root);
        } else {
            for (guint k = 0; k < cur->len; k++)
                for (xmlNode *c = ((xmlNode *)cur->pdata[k])->children; c; c = c->next)
                    if (step_matches(c, &s))
                        g_ptr_array_add(next, c);
        }
        step_clear(&s);
        g_ptr_array_free(cur, TRUE);
        cur = next;
    }
    g_strfreev(parts);
    if (!ok) {
        g_ptr_array_free(cur, TRUE);
        PWL_LOG_ERR("pwl_xml: unsupported XPath: %s", x);
        return NULL;
    }
    return make_result(cur);
}

void xmlXPathFreeObject(xmlXPathObjectPtr obj) {
    if (!obj) return;
    if (obj->nodesetval) {
        g_free(obj->nodesetval->nodeTab);
        g_free(obj->nodesetval);
    }
    g_free(obj);
}
