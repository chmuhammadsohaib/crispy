// SPDX-License-Identifier: MIT
#include <cpuid.h>
#include <stdio.h>

int main(void)
{
   unsigned a, b, c, d, b7 = 0, c7 = 0, d7 = 0;
   char brand[49] = {0};
   __get_cpuid( 1, &a, &b, &c, &d );
   __get_cpuid_count( 7, 0, &a, &b7, &c7, &d7 );
   for (unsigned i = 0; i < 3; i++) __get_cpuid( 0x80000002 + i, (unsigned *)brand + 4 * i, (unsigned *)brand + 4 * i + 1,
                                                (unsigned *)brand + 4 * i + 2, (unsigned *)brand + 4 * i + 3 );
   printf( "%s: sse3 %d ssse3 %d sse4.1 %d sse4.2 %d popcnt %d aes %d avx %d avx2 %d bmi2 %d\n", brand,
           !!(c & 1), !!(c & (1 << 9)), !!(c & (1 << 19)), !!(c & (1 << 20)), !!(c & (1 << 23)), !!(c & (1 << 25)),
           !!(c & (1 << 28)), !!(b7 & (1 << 5)), !!(b7 & (1 << 8)) );
   return 0;
}
