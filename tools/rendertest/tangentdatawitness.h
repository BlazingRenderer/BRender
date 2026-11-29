/*
 * The tangent-data witness: glTF's TANGENT rule and the native chunk's per-vertex frames, both
 * asserted on the data that comes back out rather than on a frame.
 */
#ifndef RT_TANGENTDATAWITNESS_H_
#define RT_TANGENTDATAWITNESS_H_

#include <brender.h>

#include "rt_demo.h"

br_error rt_tangent_data_witness_run(rt_demo *demo);

#endif /* RT_TANGENTDATAWITNESS_H_ */
