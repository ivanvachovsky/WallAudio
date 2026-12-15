#include <stdio.h>
#include <math.h>
#include "eq.h"
int main(void){ int8_t a[10]={12,-12,12,-12,12,-12,12,-12,12,-12}; eq_design_t d; eq_design(&d,a,48000);
 printf("peak %+.1f dB |",20*log10(d.peak)); for(int k=0;k<10;k++) printf(" %+5.1f",20*log10(eq_response(&d,eq_band_hz[k],48000))); printf("\n"); return 0;}
