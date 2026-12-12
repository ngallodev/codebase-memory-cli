#include "cbm.h"
#include <string.h>

// True when `label` names a type-like container definition (see cbm.h). Single
// source of truth for the type-resolution / registry / IMPLEMENTS / LSP-type
// consumers — adding a label here updates them all.
bool cbm_label_is_type_like(const char *label) {
    if (!label) {
        return false;
    }
    return strcmp(label, "Class") == 0 || strcmp(label, "Struct") == 0 ||
           strcmp(label, "Interface") == 0 || strcmp(label, "Enum") == 0 ||
           strcmp(label, "Type") == 0 || strcmp(label, "Trait") == 0;
}

// True when `label` names a data relation: SQL CREATE TABLE / CREATE VIEW, and
// a dbt Model (a Jinja-templated .sql file, which materializes as a warehouse
// table or view). Relations live in the registry so FROM/JOIN and dbt ref()
// lineage can resolve, and sharing one label class is what lets a dbt model's
// ref() reach a Table declared in plain DDL elsewhere in the same repository.
// They are deliberately NOT type-like: they must never satisfy inheritance,
// impl-receiver, semantic-type, or LSP-registrar lookups, and resolver
// fallbacks treat them as lineage-only targets (see cbm_label_is_registry_symbol
// call sites).
bool cbm_label_is_relation(const char *label) {
    if (!label) {
        return false;
    }
    return strcmp(label, "Table") == 0 || strcmp(label, "View") == 0 || strcmp(label, "Model") == 0;
}

// True when `label` belongs in the cross-file name registry (see cbm.h). Single
// source of truth for every registry-seeding site — full, parallel and
// incremental pipelines MUST admit the same set or an incremental re-resolve
// diverges from a clean full reindex.
bool cbm_label_is_registry_symbol(const char *label) {
    if (!label) {
        return false;
    }
    /* "Constant" is a named, file-scope-transcending symbol exactly like
     * Variable: Chialisp's `(defconstant CREATE_COIN 51)` lives in an included
     * .clib and is referenced by name from every puzzle that includes it. Left
     * out of the registry it can never be the target of a cross-file resolve,
     * and the ~half of a Chialisp graph that is constants would be unreachable.
     * It is deliberately NOT type-like (cbm_label_is_type_like): a constant
     * must never satisfy an inheritance, impl-receiver or semantic-type
     * lookup. */
    return strcmp(label, "Function") == 0 || strcmp(label, "Method") == 0 ||
           cbm_label_is_type_like(label) || strcmp(label, "Variable") == 0 ||
           strcmp(label, "Constant") == 0 || strcmp(label, "Field") == 0 ||
           cbm_label_is_relation(label);
}
