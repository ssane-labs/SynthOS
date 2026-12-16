/* the video BIOS reader of NVIDIA cards: a whole ROM */
#include <synth/nvbios.h>

#include "targets.h"

void fuzz_nvbios(const uint8_t *d, size_t n)
{
    static struct nvbios_info info;
    if (nvbios_parse(d, n, &info) == 0)
        for (int i = 0; i < info.output_count; i++)
            (void)nvbios_connector_type(info.outputs[i].conn_type);
}
