// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef DARTIMAGE_H
#define DARTIMAGE_H
#include <memory>
#include "Reader.h"

// The disk inside an Apple DART image (the data fork of a file of type 'DMd6' made by creator 'DART'), or null
// if the file is not a DART image this code reads. Only the LZH-compressed form is read; the others are reported
// with function_not_implemented_error. Throws io_error for a damaged image.
std::shared_ptr<Reader> openDARTImage(const std::shared_ptr<Reader>& file);

#endif
