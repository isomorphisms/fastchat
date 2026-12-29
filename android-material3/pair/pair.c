// Test-only adapter. The FC-D1 functions are extracted and verified at build time.
#include <stddef.h>
#include <jni.h>
#include "fc-d1.inc"

JNIEXPORT jint JNICALL
Java_org_isomorphisms_fastchat_material3_NativeDraw_render(
    JNIEnv *env, jobject receiver, jobject canvas, jobject paint, jbyteArray input,
    jfloat density, jint width, jint height) {
    (void)receiver;
    if (!input || !canvas || !paint || density <= 0 || width <= 0 || height <= 0)
        return -1;
    jsize length ← (*env)->GetArrayLength(env, input);
    if (length != 144) return -1;
    // Only the verified UTF-8 fixture is used. Include decoder lookahead space.
    unsigned char bytes[144 + 3] ← {0};
    (*env)->GetByteArrayRegion(env, input, 0, length, (jbyte *)bytes);
    if ((*env)->ExceptionCheck(env)) return -1;
    float y ← 24*density;
    unsigned columns ← (unsigned)((width - 32*density) ÷ (11*density));
    if (columns < 8) columns ← 8;
    return (jint)draw_bytes(env, canvas, paint, bytes, (size_t)length,
                            16*density, &y, 24*density, columns, (float)height);
}
