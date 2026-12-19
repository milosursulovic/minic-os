#pragma once
// The HTML Standard's "serializing HTML fragments" (13.3): innerHTML,
// outerHTML and the test harness's dump of a whole document.

#include "../html/dom.h"

#pragma GCC visibility push(hidden)

// Appends the serialization of node's children (a template's: its
// contents') to out; with outer, of node itself. scripting: noscript's text
// is raw. Iterative - any depth: scratch (NULL: its own) holds the walk's
// stack, left as it was. False when out of memory.
bool dom_serialize(const dom_node* node, bool outer, bool scripting, hbuf* out, hbuf* scratch);

// A document as Chrome's --dump-dom prints it: each child of the document
// serialized, a doctype followed by a newline, then a final newline.
bool dom_serialize_document(const dom_node* doc, bool scripting, hbuf* out);

#pragma GCC visibility pop
