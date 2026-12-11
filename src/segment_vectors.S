    .section .vectors,"ax"
    .globl segment_vectors
segment_vectors:
#define VECTOR(name) bra.w name
#include VECTORS
