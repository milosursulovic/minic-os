#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#pragma GCC visibility push(hidden)

void idt_init(void);
void idt_load(void);
void pic_remap(void);
void pit_init(void);

#pragma GCC visibility pop
