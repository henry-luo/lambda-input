#pragma once
#include <math.h>
#include <string.h>

inline bool animation_quaternion_normalize(double value[4]) {
    double length = hypot(hypot(value[0], value[1]), hypot(value[2], value[3]));
    if (!isfinite(length) || length == 0) return false;
    for (unsigned i = 0; i < 4; i++) value[i] /= length;
    return true;
}

inline bool animation_quaternion_matrix(const double value[4], double matrix[16]) {
    double q[4];memcpy(q,value,sizeof(q));if(!animation_quaternion_normalize(q)) return false;
    memset(matrix,0,16*sizeof(double));matrix[15]=1;
    for(unsigned axis=0;axis<3;axis++) {
        unsigned next=(axis+1)%3,last=(axis+2)%3;
        matrix[axis*4+axis]=1-2*(q[next]*q[next]+q[last]*q[last]);
        matrix[axis*4+next]=2*(q[axis]*q[next]-q[last]*q[3]);
        matrix[axis*4+last]=2*(q[axis]*q[last]+q[next]*q[3]);
    }
    return true;
}

