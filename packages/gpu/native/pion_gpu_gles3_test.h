/* C suite only. Record the bridge's dispatches on this thread, independently
 * of the host's own GL table and any pipeline workers. NULL stops recording. */
#ifndef PION_GPU_GLES3_TEST_H
#define PION_GPU_GLES3_TEST_H

typedef struct gl_counts {
  int calls, get, program, enabled, is_texture, error, writes, arrays, elements;
  unsigned int inject; /* one-shot glGetError result */
} gl_counts;

void pion_gpu_test_gles3_record(gl_counts *counts);

#endif
