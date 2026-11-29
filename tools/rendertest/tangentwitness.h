/*
 * The tangent-weld witness: the prepared vertex frames, the welding that decides which source
 * vertices share one, and the incremental update that can move a weld.
 */
#ifndef RT_TANGENTWITNESS_H_
#define RT_TANGENTWITNESS_H_

#include <brender.h>

#include "rt_demo.h"

br_error rt_tangent_witness_run(rt_demo *demo);

#endif /* RT_TANGENTWITNESS_H_ */
