#pragma once
#include "Desktop.h"
#include "Json.h"

namespace tv::modes {
void writeRow(MutJsonVal out, const Display& display);
void writeChoices(MutJsonVal outArr, const Display& display);
bool change(const Display& display, int width, int height);
bool restore(const Display& display);
}
