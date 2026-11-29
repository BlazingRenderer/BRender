/*
 * The bump-normal witness: the shading normal's frame, measured against a
 * prediction from the quad's geometry, its normal map and a directional light.
 */
#ifndef RT_BUMPWITNESS_H_
#define RT_BUMPWITNESS_H_

#include <brender.h>

#include "rt_demo.h"

br_error rt_bump_witness_run(rt_demo *demo, const char *device);

#endif /* RT_BUMPWITNESS_H_ */
