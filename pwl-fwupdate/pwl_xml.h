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

/*
 * pwl_xml.h -- the small part of the libxml2 API that pwl_fwupdate uses,
 * implemented on GLib's GMarkup parser.
 *
 * pwl_fwupdate only reads the XML files of the ZM16 firmware package
 * (FwPackageInfo.xml, DevMappingTable.xml, scatter.xml, checksum.xml).
 * Linking libxml2 tied the deb to the libxml2 soname of the build machine
 * (libxml2.so.2 on 22.04/24.04, libxml2.so.16 on 26.04), so one deb could
 * not serve all three. GLib is linked already.
 *
 * The names and fields are libxml2's so that pwl_fwupdate.c keeps its
 * code. Only what pwl_fwupdate needs is here:
 *   - xmlReadFile(): UTF-8 documents; whitespace text nodes and comments
 *     are kept as libxml2 keeps them; line ends become "\n"; tab, CR and
 *     LF in attribute values become spaces -- also when written as
 *     &#9; &#10; &#13;, which libxml2 would keep (GMarkup expands them
 *     first); DOCTYPE and processing instructions are skipped. Only UTF-8:
 *     UTF-16 or another declared encoding with non-ASCII bytes fails.
 *   - xmlXPathEvalExpression(): "//name", and absolute paths of plain
 *     steps with at most one [@attr='value'] predicate per step, e.g.
 *     /Package/OEMSSIDList/OEMSSID[@Subsysid='x']/CarrierList/Carrier.
 *     Names are letters, digits, '_', '-', '.', ':'; no spaces inside
 *     the predicate. A predicate value may hold any character but its
 *     own quote.
 *     Anything else is an error (NULL, logged), never a guess.
 *   - Parse and XPath errors go to the log through PWL_LOG_ERR.
 */

#ifndef __PWL_XML_H__
#define __PWL_XML_H__

#include <glib.h>

typedef unsigned char xmlChar;

typedef enum {
    XML_ELEMENT_NODE = 1,
    XML_TEXT_NODE = 3,
    XML_COMMENT_NODE = 8,
} xmlElementType;

typedef struct _xmlAttr {
    xmlChar *name;
    xmlChar *value;
    struct _xmlAttr *next;
} xmlAttr;

struct _xmlDoc;

typedef struct _xmlNode {
    xmlElementType type;
    xmlChar *name;              /* element name; "text" or "comment" otherwise */
    xmlChar *content;           /* text and comment nodes */
    xmlAttr *properties;        /* element attributes, in document order */
    struct _xmlNode *children;
    struct _xmlNode *last;
    struct _xmlNode *next;
    struct _xmlNode *parent;
    struct _xmlDoc *doc;
} xmlNode;
typedef xmlNode *xmlNodePtr;

typedef struct _xmlDoc {
    xmlNode *root;
} xmlDoc;
typedef xmlDoc *xmlDocPtr;

typedef struct {
    int nodeNr;
    xmlNodePtr *nodeTab;
} xmlNodeSet;
typedef xmlNodeSet *xmlNodeSetPtr;

typedef struct {
    xmlNodeSetPtr nodesetval;
} xmlXPathObject;
typedef xmlXPathObject *xmlXPathObjectPtr;

typedef struct {
    xmlDocPtr doc;
} xmlXPathContext;
typedef xmlXPathContext *xmlXPathContextPtr;

#define xmlXPathNodeSetIsEmpty(ns) ((ns) == NULL || (ns)->nodeNr == 0 || (ns)->nodeTab == NULL)

xmlDocPtr xmlReadFile(const char *filename, const char *encoding, int options);
void xmlFreeDoc(xmlDocPtr doc);
xmlNodePtr xmlDocGetRootElement(xmlDocPtr doc);
xmlChar *xmlGetProp(const xmlNode *node, const xmlChar *name);
xmlChar *xmlNodeListGetString(xmlDocPtr doc, const xmlNode *list, int inLine);
int xmlStrcmp(const xmlChar *a, const xmlChar *b);
void xmlFree(void *mem);

xmlXPathContextPtr xmlXPathNewContext(xmlDocPtr doc);
void xmlXPathFreeContext(xmlXPathContextPtr ctx);
xmlXPathObjectPtr xmlXPathEvalExpression(const xmlChar *expr, xmlXPathContextPtr ctx);
void xmlXPathFreeObject(xmlXPathObjectPtr obj);

#endif /* __PWL_XML_H__ */
