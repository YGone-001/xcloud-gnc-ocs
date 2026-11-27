#if !defined(OGS_APP_INSIDE) && !defined(OGS_APP_COMPILATION)
#error "This header cannot be included directly."
#endif

#ifndef OGS_YAML_H
#define OGS_YAML_H

#include <yaml.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OGS_YAML_ARRAY_RECURSE(ARRAY, ITERATOR) \
    if (ogs_yaml_iter_type(ARRAY) == YAML_MAPPING_NODE) { \
        memcpy((ITERATOR), (ARRAY), sizeof(ogs_yaml_iter_t)); \
    } else if (ogs_yaml_iter_type(ARRAY) == YAML_SEQUENCE_NODE) { \
        ogs_yaml_iter_recurse((ARRAY), (ITERATOR)); \
    } else if (ogs_yaml_iter_type(ARRAY) == YAML_SCALAR_NODE) { \
        break; \
    } else \
        ogs_assert_if_reached();

#define OGS_YAML_ARRAY_NEXT(ARRAY, ITERATOR) \
    if (ogs_yaml_iter_type(ARRAY) == YAML_SEQUENCE_NODE && \
        !ogs_yaml_iter_next(ARRAY)) break; \
    OGS_YAML_ARRAY_RECURSE(ARRAY, ITERATOR);

typedef struct {
    yaml_document_t *document;
    yaml_node_t *node;
    yaml_node_pair_t *pair;
    yaml_node_item_t *item;
} ogs_yaml_iter_t;

void ogs_yaml_iter_init(ogs_yaml_iter_t *iter, yaml_document_t *document);
int ogs_yaml_iter_next(ogs_yaml_iter_t *iter);
void ogs_yaml_iter_recurse(ogs_yaml_iter_t *parent, ogs_yaml_iter_t *iter);

int ogs_yaml_iter_type(ogs_yaml_iter_t *iter);
const char *ogs_yaml_iter_key(ogs_yaml_iter_t *iter);
const char *ogs_yaml_iter_value(ogs_yaml_iter_t *iter);
int ogs_yaml_iter_has_value(ogs_yaml_iter_t *iter);
int ogs_yaml_iter_bool(ogs_yaml_iter_t *iter);

#ifdef __cplusplus
}
#endif

#endif /* OGS_YAML_H */
