// MKSM: the one call a game makes (ps2_vu_translated.h).
#include "ps2_vu_translated.h"

#include "vu1n_api.h"

bool ps2xInstallVuTranslation(PS2Runtime &runtime)
{
    size_t vu1Count = 0u;
    size_t vu0Count = 0u;
    vu1nPrograms(vu1Count);
    vu0nPrograms(vu0Count);
    ps2xInstallVu1(runtime);
    ps2xInstallVu0(runtime);
    return vu1Count != 0u || vu0Count != 0u;
}
