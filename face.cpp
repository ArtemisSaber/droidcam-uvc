// The face detector, YuNet, behind one C function. It only calculates: no files, no sockets.
// Compiled as a single unit, with its own flags (see Makefile).
#include "yunet/facedetectcnn.cpp"
#include "yunet/facedetectcnn-model.cpp"
#include "yunet/facedetectcnn-data.cpp"
extern "C" {
#include "common.h"
}

// Faces in an upright BGR picture, best first, as fractions of its size, and how sure it is of the best
// (0 if there is none). Not thread-safe.
extern "C" int find_faces(uint8_t *bgr, int w, int h, struct box *out, int max, double *sure)
{
    int n = 0; *sure = 0;
    for (const FaceRect &f : objectdetect_cnn(bgr, w, h, w * 3)) {
        if (n == max || f.score < 0.6f) break;
        if (f.w < 1 || f.h < 1) continue;
        if (!n) *sure = f.score;
        out[n++] = { double(f.x) / w, double(f.y) / h, double(f.w) / w, double(f.h) / h };
    }
    return n;
}
