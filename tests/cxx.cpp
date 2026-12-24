// A generated header implemented in a C++ translation unit. The headers wrap
// themselves in extern "C" and are meant to be usable from C++, but every
// other test compiles as C23, so nothing would notice that breaking.
//
// shape.h is the one with a tagged union, and the tag enum is the construct
// C++ scopes differently from C. Built twice, at C++17 and C++20, because the
// two disagree about enums nested in a struct.
#define SHAPE_IMPLEMENTATION
#define SHAPE_DEFAULTS
#include "shape.h"

#include <cstdio>
#include <cstring>

#include "check.h"

static char buf[4096], out[4096];

int main()
{
    const char *msg = "{\"name\":\"a\",\"geometry\":{\"radius\":2.5}}";
    size_t len = strlen(msg);
    memcpy(buf, msg, len + 1);

    ShapeHeap  perm_heap = {}, scratch_heap = {};
    ShapeArena perm      = shape_heap(&perm_heap);
    ShapeArena scratch   = shape_heap(&scratch_heap);
    ShapeShape shape     = {};
    shape_decode_shape(buf, len, &perm, &scratch, &shape);

    // The enumerator has to be nameable from C++, and name the value the
    // decoder wrote.
    CHECK(shape.geometry.kind == SHAPE_GEOMETRY_CIRCLE);
    CHECK(shape.geometry.circle.radius == 2.5);
    CHECK(strcmp(shape.name, "a") == 0);

    // And the enum's own name has to be usable on its own, not only through a
    // member -- which is what C++ takes away when the enum nests in a struct.
    ShapeGeometryKind kind = shape.geometry.kind;
    CHECK(kind == SHAPE_GEOMETRY_CIRCLE);

    // Round-tripped rather than compared to a literal: how a double comes back
    // out is the float formatter's business, not this test's.
    size_t need = shape_encode_shape(&shape, out, sizeof out);
    ShapeShape again = {};
    shape_decode_shape(out, need, &perm, &scratch, &again);
    CHECK(again.geometry.kind == shape.geometry.kind);
    CHECK(again.geometry.circle.radius == shape.geometry.circle.radius);

    shape_heap_free(&perm_heap);
    shape_heap_free(&scratch_heap);
    return check_report();
}
