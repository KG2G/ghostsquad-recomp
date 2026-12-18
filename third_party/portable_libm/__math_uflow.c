#include "libm.h"

double gsqpm_k__math_uflow(uint32_t sign)
{
	return gsqpm_k__math_xflow(sign, 0x1p-767);
}
