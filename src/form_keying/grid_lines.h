#pragma once

// The lines of a grid of like fields are named along one axis
// (AssignOptions::grid_lines).
//
// A grid of like fields has a label before each row and a head over each
// column, or the other way round, and a field takes one as its key and the
// other as its hint. A head set right over the first row touches that
// row's fields, so they took the head as their key and the row's label as
// their hint, while every row under it took its label as key and the head
// as hint: "Dependent 1" for the first name, "(2) Last name" for the last.
// Where an amount is set in two boxes the head became the key of both as
// one field, and that field had no hint at all.
//
// A field is keyed by the head of a line when the other fields of that
// line (down the column of a head over or under it, along the row of one
// beside it) carry the head as their hint, their keys coming from the
// other axis, and none of them has it as its key. The fields that carry it
// must keep their own keys: a field whose carriers are all renamed
// themselves stays as it is, since renamed they have its head as their
// key. Such a field is named like them:
// - a field of one value by its hint, with the head as its hint;
// - the values of a field of several, each as a field of its own, by the
//   label across the head's line that the first of them has (aligned,
//   cheaper than no key, and seen from the same side by a like value on
//   that line: what a hint is), with the head as hint. When one of them
//   has no candidate for that label the field stays as it is.

#include "form_keying/types.h"

namespace grparse::form_keying {

// Renames the fields the heads of grid lines key. Each renamed field
// stands where the field it came from stood. The program and its optimum
// are the same either way.
void name_grid_lines(Assignment* assignment);

}  // namespace grparse::form_keying
