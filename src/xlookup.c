/**
 * @file
 *
 * @date Created  on Aug 30, 2024
 * @author Attila Kovacs
 *
 *   Lookup table for faster field access in large fixed-layout structures.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

/// \cond PRIVATE

#define __XCHANGE_INTERNAL_API__      ///< Use internal definitions
#include "xchange.h"
#include "xmutex.h"

typedef struct LookupEntry {
  long hash;
  char *key;                ///< dynamically allocated.
  XField *field;
  struct LookupEntry *next;
} XLookupEntry;

typedef struct {
  XLookupEntry **table;
  int nBins;
  int nEntries;
  xmut_type mutex;
} XLookupPrivate;

/// \endcond

static unsigned long xGetHash(const char *str) {
  int i;
  unsigned long long hash = 1469598103934665603ULL;  /* FNV-1a 64-bit offset basis */

  if(!str) return 0;
  for(i=0; str[i]; i++) {
    hash ^= (unsigned char) str[i];
    hash *= 1099511628211ULL;                        /* FNV-1a 64-bit prime */
  }
  return (unsigned long) hash;
}

static XLookupEntry *xGetLookupEntryAsync(const XLookupTable *tab, const char *key, unsigned long hash) {
  const XLookupPrivate *p;
  XLookupEntry *e;

  p = (XLookupPrivate *) tab->priv;
  if(!p) {
    x_error(0, EINVAL, "xGetLookupEntryAsync", "lookup table not initialized");
    return NULL;
  }

  for(e = p->table[(int) (hash % p->nBins)]; e != NULL; e = e->next) if(strcmp(e->key, key) == 0) return e;

  return NULL;
}

static int xLookupPutAsync(XLookupTable *tab, const char *prefix, const XField *field, XField **oldValue) {
  XLookupPrivate *p = (XLookupPrivate *) tab->priv;
  const char *id = prefix ? xGetAggregateID(prefix, field->name) : xStringCopyOf(field->name);
  unsigned long hash = xGetHash(id);
  XLookupEntry *e = xGetLookupEntryAsync(tab, id, hash);
  int idx;

  if(e) {
    if(id) free((char *) id);
    if(oldValue) *oldValue = e->field;
    e->field = (XField *) field;
    return 1;
  }

  e = (XLookupEntry *) calloc(1, sizeof(XLookupEntry));
  x_check_alloc(e);

  e->hash = hash;
  e->key = (char *) id;
  e->field = (XField *) field;

  idx = hash % p->nBins;

  e->next = p->table[idx];
  p->table[idx] = e;
  p->nEntries++;

  return 0;
}

static XField *xLookupRemoveAsync(XLookupTable *tab, const char *id) {
  XLookupPrivate *p = (XLookupPrivate *) tab->priv;
  XLookupEntry *e, *last = NULL;
  unsigned long hash = xGetHash(id);
  int idx = (int) (hash % p->nBins);

  for(e = p->table[idx]; e != NULL; e=e->next) {
    if(strcmp(e->key, id) == 0) {
      XField *f = e->field;

      p->nEntries--;
      if(last) last->next = e->next;
      else p->table[idx] = e->next;

      free(e->key);
      free(e);
      return f;
    }
    last = e;
  }

  return NULL;
}

/**
 * Returns the number of fields in the lookup table.
 *
 * @param tab   Pointer to the lookup table
 * @return      the number of fields stored, or an error &lt;0 (usually X_NO_INIT) if the lookup
 *              table is invalid
 *
 */
long xLookupCount(const XLookupTable *tab) {
  const XLookupPrivate *p;

  if(!tab || !tab->priv) return 0;
  p = (XLookupPrivate *) tab->priv;
  return p->nEntries;
}

/**
 * Puts a field into the lookup table with the specified aggregate ID prefix. For example, if the prefix
 * is "system:subsystem", and the field's name is "property", then the field will be available as
 * "system:subsystem:property" in the lookup.
 *
 * @param tab         Pointer to a lookup table
 * @param prefix      The aggregate ID prefix before the field's name, not including a separator
 * @param field       The field
 * @param oldValue    (optional) pointer to a buffer in which to return the old field value (if any) stored
 *                    under the same name. It may be NULL if not needed.
 * @return            0 if successfully added a new field, 1 if updated an existing fields, or else
 *                    X_NULL if either of the arguments were NULL, or X_NO_INIT if the table was not
 *                    properly initialized, or else X_FAILURE if some other error.
 *
 * @sa xLookupPutAll()
 * @sa xLookupRemove()
 */
int xLookupPut(XLookupTable *tab, const char *prefix, const XField *field, XField **oldValue) {
  static const char *fn = "xLookupPut";

  // cppcheck-suppress constVariablePointer
  XLookupPrivate *p;
  int res;

  if(!tab) return x_error(X_NULL, EINVAL, fn, "input table is NULL");
  if(!field) return x_error(X_NULL, EINVAL, fn, "input field is NULL");

  p = (XLookupPrivate *) tab->priv;
  if(!p) return x_error(X_NO_INIT, EINVAL, fn, "lookup table not initialized");

  xmut_lock(&p->mutex);
  res = xLookupPutAsync(tab, prefix, field, oldValue);
  xmut_unlock(&p->mutex);

  return res;
}

/**
 * Removes a field from a lookup table.
 *
 * @param tab   Pointer to the lookup table
 * @param id    The aggregate ID of the field as stored in the lookup
 * @return      The field that was removed, or else NULL if not found.
 *
 * @sa xLookupRemoveAll()
 * @sa xLookupPut()
 */
XField *xLookupRemove(XLookupTable *tab, const char *id) {
  static const char *fn = "xLookupRemove";

  // cppcheck-suppress constVariablePointer
  XLookupPrivate *p;
  XField *f;

  if(!tab || !id) {
    x_error(X_NULL, EINVAL, fn, "NULL input: tab = %p, id = %p", tab, id);
    return NULL;
  }

  p = (XLookupPrivate *) tab->priv;
  if(!p) {
    x_error(0, EINVAL, fn, "lookup table not initialized");
    return NULL;
  }

  xmut_lock(&p->mutex);
  f = xLookupRemoveAsync(tab, id);
  xmut_unlock(&p->mutex);

  return f;
}



static int xLookupPutAllAsync(XLookupTable *tab, const char *prefix, const XStructure *s, XBoolean recursive) {
  XField *f;
  int lp = prefix ? strlen(prefix) : 0;
  int N = 0;

  for(f = s->firstField; f != NULL; f = f->next) {
    xLookupPutAsync(tab, prefix, f, NULL);
    N++;

    if(f->type == X_STRUCT && recursive) {
      XStructure *sub = (XStructure *) f->value;
      size_t plen;
      char *p1;
      int count;

      plen = lp + strlen(f->name) + 2 * sizeof(X_SEP) + 12;
      p1 = (char *) malloc(plen);
      x_check_alloc(p1);

      count = xGetFieldCount(f);
      while(--count >= 0) {
        int n = 0;
        if(prefix) n = x_snprintf(p1, plen, "%s" X_SEP, prefix);

        if(f->ndim == 0) x_snprintf(&p1[n], plen - n, "%s", f->name);
        else x_snprintf(&p1[n], plen - n, "%s" X_SEP "%d", f->name, (count + 1));

        N += xLookupPutAllAsync(tab, p1, &sub[count], TRUE);
      }

      free(p1);
    }
  }

  return N;
}

static int xLookupRemoveAllAsync(XLookupTable *tab, const char *prefix, const XStructure *s, XBoolean recursive) {
  XField *f;
  int lp = prefix ? strlen(prefix) : 0;
  int N = 0;

  for(f = s->firstField; f != NULL; f = f->next) {
    char *id = xGetAggregateID(prefix, f->name);
    xLookupRemoveAsync(tab, id);
    free(id);
    N++;

    if(f->type == X_STRUCT && recursive) {
      XStructure *sub = (XStructure *) f->value;
      size_t plen;
      char *p1;
      int count;

      plen = lp + strlen(f->name) + 2 * sizeof(X_SEP) + 12;
      p1 = (char *) malloc(plen);
      x_check_alloc(p1);

      count = xGetFieldCount(f);
      while(--count >= 0) {
        int n = 0;
        if(prefix) n = x_snprintf(p1, plen, "%s" X_SEP, prefix);

        if(f->ndim == 0) x_snprintf(&p1[n], plen - n, "%s", f->name);
        else x_snprintf(&p1[n], plen - n, "%s" X_SEP "%d", f->name, (count + 1));

        N += xLookupRemoveAllAsync(tab, p1, &sub[count], TRUE);
      }

      free(p1);
    }
  }

  return N;
}


/**
 * Puts all fields from a structure into the lookup table with the specified aggregate ID prefix, with or without
 * including embedded substructures. For example,  if the prefix is "system:subsystem", and a field's name is
 * "property", then that field will be available as "system:subsystem:property" in the lookup.
 *
 * @param tab         Pointer to a lookup table
 * @param prefix      The aggregate ID prefix before the field's name, not including a separator
 * @param s           The structure
 * @param recursive   Whether to include fields in all substructures recursively also.
 * @return            the number of fields added (&gt;=0), or else X_NULL if either of the arguments were NULL,
 *                    or X_NO_INIT if the table was not initialized, or else X_FAILURE if some other error.
 *
 * @sa xLookupRemoveAll()
 */
int xLookupPutAll(XLookupTable *tab, const char *prefix, const XStructure *s, XBoolean recursive) {
  static const char *fn = "xLookupPutAll";

  // cppcheck-suppress constVariablePointer
  XLookupPrivate *p;
  int n;

  if(!tab) return x_error(X_NULL, EINVAL, fn, "input table is NULL");
  if(!s) return x_error(X_NULL, EINVAL, fn, "input structure is NULL");

  p = (XLookupPrivate *) tab->priv;
  if(!p) return x_error(X_NO_INIT, EINVAL, fn, "lookup table not initialized");

  xmut_lock(&p->mutex);
  n = xLookupPutAllAsync(tab, prefix, s, recursive);
  xmut_unlock(&p->mutex);

  prop_error(fn, n);
  return n;
}

/**
 * Removes all fields of a structure from the lookup table with the specified aggregate ID prefix, with or without
 * including embedded substructures. For example, if the prefix is "system:subsystem", and a field's name is
 * "property", then the field referred to as "system:subsystem:property" in the lookup is affected.
 *
 * @param tab         Pointer to a lookup table
 * @param prefix      The aggregate ID prefix before the field's name, not including a separator
 * @param s           The structure
 * @param recursive   Whether to include fields in all substructures recursively also.
 * @return            the number of fields removed (&gt;=0), or else X_NULL if either of the arguments were NULL,
 *                    or X_NO_INIT if the table was not initialized, or else X_FAILURE if some other error.
 *
 * @sa xLookupRemoveAll()
 */
int xLookupRemoveAll(XLookupTable *tab, const char *prefix, const XStructure *s, XBoolean recursive) {
  static const char *fn = "xLookupRemoveAll";

  // cppcheck-suppress constVariablePointer
  XLookupPrivate *p;
  int n;

  if(!tab) return x_error(X_NULL, EINVAL, fn, "input table is NULL");
  if(!s) return x_error(X_NULL, EINVAL, fn, "input structure is NULL");

  p = (XLookupPrivate *) tab->priv;
  if(!p) return x_error(X_NO_INIT, EINVAL, fn, "lookup table not initialized");

  xmut_lock(&p->mutex);
  n = xLookupRemoveAllAsync(tab, prefix, s, recursive);
  xmut_unlock(&p->mutex);

  prop_error(fn, n);
  return n;
}

/**
 * Allocates a new lookup with the specified hash size. The hash size should correspond to the number of elements
 * stored in the lookup. If it's larger or roughly equal to the number of elements to be stored, then the lookup
 * time will stay approximately constant with the number of elements. If the size is much smaller than the number
 * of elements _N_ stored, then the lookup time will scale as _O(N/size)_ typically.
 *
 * @param size    The number of hash bins to allocate
 * @return        The new lookup table, or else NULL if there was an error.
 *
 * @sa xCreateLookup()
 * @sa xDestroyLookup()
 */
XLookupTable *xAllocLookup(unsigned int size) {
  XLookupTable *tab;
  // cppcheck-suppress constVariablePointer
  XLookupPrivate *p;

  unsigned int n = 2;

  if(size < 1) {
    x_error(0, errno, "xAllocLookup", "invalid size: %d", size);
    return NULL;
  }

  while(n < size) n <<= 1;

  p = (XLookupPrivate *) calloc(1, sizeof(XLookupPrivate));
  x_check_alloc(p);

  p->table = (XLookupEntry **) calloc(n, sizeof(XLookupEntry *));
  x_check_alloc(p->table);

  p->nBins = n;

#if THREAD_SAFE
  xmut_init(&p->mutex);
#endif

  tab = (XLookupTable *) calloc(1, sizeof(XLookupTable));
  x_check_alloc(tab);

  tab->priv = p;

  return tab;
}

/**
 * Creates a fast name lookup table for the fields of structure, with or without including fields of embedded
 * substructures also. For structures with a large number of fields, such a lookup can significantly
 * improve access times for retrieving specific fields from a structure. However, the lookup will not
 * track fields added or removed after its creation, and so it is suited for accessing structures with a
 * fixed layout only.
 *
 * Since the lookup table contains references to the fields in the structure, you should not destroy the
 * fields as long as the lookup table is used (but you may call free() the structure itself).
 *
 * Once the lookup table is no longer used, the caller should explicitly destroy it with `xDestroyLookup()`
 *
 * @param s           Pointer to a structure, for which to create a field lookup.
 * @param recursive   Whether to include fields from substructures recursively in the lookup.
 * @return            The lookup table, or NULL if there was an error (errno will inform about the type of
 *                    error).
 *
 * @sa xLookupField()
 * @sa xDestroyLookup()
 */
XLookupTable *xCreateLookup(const XStructure *s, XBoolean recursive) {
  static const char *fn = "xCreateLookup";

  XLookupTable *l;

  if(s == NULL) {
    x_error(0, EINVAL, fn, "input structure is NULL");
    return NULL;
  }

  l = xAllocLookup(recursive ? xDeepCountFields(s) : xCountFields(s));
  if(!l) return x_trace_null(fn, NULL);

  xLookupPutAllAsync(l, NULL, s, recursive);

  return l;
}

/**
 * Returns a named field from a lookup table. When retriving a large number (hundreds or more) fields by name
 * from very large structures, this methods of locating the relevant data can be significantly faster than the
 * xGetField() / xGetSubstruct() approach.
 *
 * Note however, that preparing the lookup table has significant _O(N)_ computational cost also, whereas
 * retrieving _M_ fields with xGetField() / xGetSubstruct() have costs that scale _O(N&times;M)_. Therefore, a
 * lookup table is practical only if you are going to use it repeatedly, many times over. As a rule of thumb,
 * lookups may have the advantage if accessing fields in a structure by name hundreds of times, or more.
 *
 * @param tab       Pointer to the lookup table
 * @param id        The aggregate ID of the field to find.
 * @return          The corresponding field or NULL if no such field exists or tab was NULL.
 *
 * @sa xCreateLookup()
 * @sa xGetField()
 */
XField *xLookupField(const XLookupTable *tab, const char *id) {
  static const char *fn = "xLookupField";

  const XLookupEntry *e;
  // cppcheck-suppress constVariablePointer
  XLookupPrivate *p;

  if(!tab || !id) {
    x_error(0, EINVAL, fn, "null parameter: tab=%p, id=%p", tab, id);
    return NULL;
  }

  p = (XLookupPrivate *) tab->priv;
  if(!p) {
    x_error(0, EINVAL, fn, "lookup table not initialized");
    return NULL;
  }

  xmut_lock(&p->mutex);
  e = xGetLookupEntryAsync(tab, id, xGetHash(id));
  xmut_unlock(&p->mutex);

  return e ? e->field : NULL;
}




/**
 * Destroys a lookup table, freeing up its in-memory resources. Depending on the option
 * argument, the fields referenced by the lookup table may also be destroyed, or else
 * left to remain, in case they are referenced externally also.
 *
 * @param tab             Pointer to the lookup table to destroy.
 * @param destroyFields   Whether to destroy the field data that is referenced also.
 *
 * @sa xDestroyLookup()
 * @sa xDestroyLookupAndData()
 * @sa xCreateLookup()
 */
static void xDestroyLookupOption(XLookupTable *tab, XBoolean destroyFields) {
  // cppcheck-suppress constVariablePointer
  XLookupPrivate *p;

  if(!tab || !tab->priv) return;

  p = (XLookupPrivate *) tab->priv;

  if(p->table) {
    int i;
    for (i = 0; i < p->nBins; i++) {
      XLookupEntry *e = p->table[i];

      while(e != NULL) {
        XLookupEntry *next = e->next;
        if(e->key) free(e->key);
        if(destroyFields) xDestroyField(e->field);
        free(e);
        e = next;
      }
    }

    free(p->table);
    xmut_destroy(&p->mutex);
  }

  p->nEntries = 0;
  p->nBins = 0;

  free(p);
  free(tab);
}

/**
 * Destroys a lookup table, freeing up it's in-memory resources, including the data
 * that is referenced in the lookup table.
 *
 * @param tab     Pointer to the lookup table to destroy.
 *
 * @sa xDestroyLookup()
 * @sa xCreateLookup()
 *
 * @since 1.1
 */
void xDestroyLookupAndData(XLookupTable *tab) {
  xDestroyLookupOption(tab, TRUE);
}

/**
 * Destroys a lookup table, freeing up it's in-memory resources. However, since the
 * lookup table contains references to XField data, which may be used elsewhere, the
 * values themselves are not destroyed.
 *
 * @param tab     Pointer to the lookup table to destroy.
 *
 * @sa xDestroyLookupAndData()
 * @sa xCreateLookup()
 */
void xDestroyLookup(XLookupTable *tab) {
  xDestroyLookupOption(tab, FALSE);
}
