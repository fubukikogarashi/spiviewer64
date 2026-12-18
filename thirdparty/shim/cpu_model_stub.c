/* The zig/mingw toolchain does not provide the GCC CPU-detection data used by
   __builtin_cpu_supports() in UnRAR. All features read as "not available", so UnRAR
   uses its portable (non-SSE / non-AES-NI) code paths. */
struct __processor_model {
    unsigned int __cpu_vendor;
    unsigned int __cpu_type;
    unsigned int __cpu_subtype;
    unsigned int __cpu_features[1];
} __cpu_model = {0, 0, 0, {0}};
unsigned int __cpu_features2[3] = {0, 0, 0};
