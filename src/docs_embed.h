#ifndef METTLE_DOCS_EMBED_H
#define METTLE_DOCS_EMBED_H

#include <stddef.h>

size_t mettle_doc_count(void);
const char *mettle_doc_topic(size_t index);
const char *mettle_doc_text(size_t index, size_t *length);
int mettle_doc_find(const char *topic);

#endif
