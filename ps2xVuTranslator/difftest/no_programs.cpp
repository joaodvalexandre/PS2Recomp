// Stands in for the tables vu1gen generates (vu1nPrograms, vu0nPrograms): this build has no translated program.
#include "vu1n_api.h"

const Vu1nProgram *vu1nPrograms(size_t &count)
{
    count = 0u;
    return nullptr;
}

const Vu0nProgram *vu0nPrograms(size_t &count)
{
    count = 0u;
    return nullptr;
}
