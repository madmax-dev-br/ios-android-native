// JNI bridge for lab.iosnative.MainActivity.
#include "runtime.h"
#include <jni.h>
#include <stdlib.h>
#include <string.h>

void jni_use_swiftui_embedder(void);
int session_run(const uint8_t *bytes, size_t len, const char *name, const char *sandbox_root, const char *sysroot, int argc, char **argv);

JNIEXPORT jint JNICALL Java_lab_iosnative_MainActivity_nativeRun(JNIEnv *env, jclass cls, jbyteArray data, jstring jname, jstring jroot, jstring jsys, jstring jbundle, jobjectArray jargs) {
  (void)cls;
  jsize n = (*env)->GetArrayLength(env, data);
  uint8_t *b = malloc(n);
  (*env)->GetByteArrayRegion(env, data, 0, n, (jbyte *)b);
  const char *name = (*env)->GetStringUTFChars(env, jname, NULL);
  const char *root = (*env)->GetStringUTFChars(env, jroot, NULL);
  const char *sys = (*env)->GetStringUTFChars(env, jsys, NULL);
  char argv0[256]; snprintf(argv0, sizeof argv0, "/var/containers/Bundle/Application/app/%s", name);
  // launch arguments after argv[0] (the APK's: the user's languages and region, as -AppleLanguages / -AppleLocale)
  int na = jargs ? (*env)->GetArrayLength(env, jargs) : 0;
  char **argv = calloc((size_t)na + 2, sizeof *argv); argv[0] = argv0;
  for (int i = 0; i < na; i++) {
    jstring s = (*env)->GetObjectArrayElement(env, jargs, i);
    const char *u = (*env)->GetStringUTFChars(env, s, NULL); argv[i + 1] = strdup(u);
    (*env)->ReleaseStringUTFChars(env, s, u); (*env)->DeleteLocalRef(env, s);
  }
  const char *bundle = jbundle ? (*env)->GetStringUTFChars(env, jbundle, NULL) : NULL;
  g_bundle_src = bundle;   // the .ipa's Name.app, extracted by the Java side: copied into the app's container
  jni_use_swiftui_embedder();   // SwiftUI apps draw in lab.iosnative.SwiftUIView
  int rc = session_run(b, n, name, root, sys, na + 1, argv);
  for (int i = 1; i <= na; i++) free(argv[i]);
  free(argv);
  g_bundle_src = NULL;
  if (bundle) (*env)->ReleaseStringUTFChars(env, jbundle, bundle);
  (*env)->ReleaseStringUTFChars(env, jname, name);
  (*env)->ReleaseStringUTFChars(env, jroot, root);
  (*env)->ReleaseStringUTFChars(env, jsys, sys);
  free(b);   // the mapped image keeps its own copy
  return rc;
}

// bytes, decoded as UTF-8 on the Java side (guest output is not guaranteed to be modified UTF-8)
JNIEXPORT jbyteArray JNICALL Java_lab_iosnative_MainActivity_nativePoll(JNIEnv *env, jclass cls) {
  (void)cls;
  static char buf[65536];
  size_t n = console_take(buf, sizeof buf);
  jbyteArray out = (*env)->NewByteArray(env, (jsize)n);
  (*env)->SetByteArrayRegion(env, out, 0, (jsize)n, (const jbyte *)buf);
  return out;
}

JNIEXPORT jint JNICALL Java_lab_iosnative_MainActivity_nativeSymbolCount(JNIEnv *env, jclass cls) {
  (void)env; (void)cls; return (jint)host_symbol_count();
}

// ---------------- the SwiftUI embedder (native/swiftui_host.h) over lab.iosnative.SwiftUIView ----------------
// The guest's main thread calls these; it is attached to the VM on first use and detached when it exits.
#include "swiftui_host.h"
#include "car.h"
#include <pthread.h>

static JavaVM *g_vm;
static jclass g_sv;   // lab.iosnative.SwiftUIView (global ref)
static jmethodID m_measure, m_metrics, m_surface, m_present, m_open_url, m_bitmap, m_bitmap_release, m_text_focus, m_text_blur, m_heif;
static pthread_key_t g_attach_key;

static void detach(void *p) { (void)p; if (g_vm) (*g_vm)->DetachCurrentThread(g_vm); }

JNIEXPORT jint JNI_OnLoad(JavaVM *vm, void *reserved) {
  (void)reserved;
  g_vm = vm;
  pthread_key_create(&g_attach_key, detach);
  JNIEnv *env;
  if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) return JNI_ERR;
  jclass c = (*env)->FindClass(env, "lab/iosnative/SwiftUIView");
  if (!c) return JNI_ERR;
  g_sv = (*env)->NewGlobalRef(env, c);
  m_measure = (*env)->GetStaticMethodID(env, c, "measure", "([B[B)D");
  m_metrics = (*env)->GetStaticMethodID(env, c, "metrics", "([B[D)V");
  m_surface = (*env)->GetStaticMethodID(env, c, "surface", "([D)V");
  m_present = (*env)->GetStaticMethodID(env, c, "present", "([BD)I");
  m_open_url = (*env)->GetStaticMethodID(env, c, "openUrl", "([B)I");
  m_bitmap = (*env)->GetStaticMethodID(env, c, "bitmap", "([BIII[B)V");
  m_bitmap_release = (*env)->GetStaticMethodID(env, c, "bitmapRelease", "([B)V");
  m_text_focus = (*env)->GetStaticMethodID(env, c, "textFocus", "(IDDDDI[B)V");
  m_text_blur = (*env)->GetStaticMethodID(env, c, "textBlur", "(I)V");
  m_heif = (*env)->GetStaticMethodID(env, c, "decodeHeif", "([B)[B");
  if (!m_heif || !m_text_focus || !m_text_blur || !m_bitmap || !m_bitmap_release || !m_measure || !m_metrics || !m_surface || !m_present || !m_open_url) return JNI_ERR;
  return JNI_VERSION_1_6;
}

static JNIEnv *jenv(void) {
  JNIEnv *env;
  if ((*g_vm)->GetEnv(g_vm, (void **)&env, JNI_VERSION_1_6) == JNI_OK) return env;
  JavaVMAttachArgs a = { JNI_VERSION_1_6, "ios-guest-main", NULL };
  if ((*g_vm)->AttachCurrentThread(g_vm, &env, &a) != JNI_OK) guest_fail("swiftui embedder: AttachCurrentThread failed");
  pthread_setspecific(g_attach_key, (void *)1);
  return env;
}
static jbyteArray bytes(JNIEnv *env, const char *s, size_t n) {
  jbyteArray b = (*env)->NewByteArray(env, (jsize)n);
  if (n) (*env)->SetByteArrayRegion(env, b, 0, (jsize)n, (const jbyte *)s);
  return b;
}
static void check(JNIEnv *env, const char *what) {
  if (!(*env)->ExceptionCheck(env)) return;
  (*env)->ExceptionDescribe(env);
  (*env)->ExceptionClear(env);
  guest_fail("swiftui embedder: the Java side of %s threw (logcat has the stack)", what);
}

static double j_measure(const char *spec, size_t sl, const char *text, size_t tl) {
  JNIEnv *env = jenv();
  jbyteArray a = bytes(env, spec, sl), b = bytes(env, text, tl);
  double w = (*env)->CallStaticDoubleMethod(env, g_sv, m_measure, a, b);
  check(env, "measure_text");
  (*env)->DeleteLocalRef(env, a); (*env)->DeleteLocalRef(env, b);
  return w;
}
static void j_metrics(const char *spec, size_t sl, double out[4]) {
  JNIEnv *env = jenv();
  jbyteArray a = bytes(env, spec, sl);
  jdoubleArray o = (*env)->NewDoubleArray(env, 4);
  (*env)->CallStaticVoidMethod(env, g_sv, m_metrics, a, o);
  check(env, "font_metrics");
  (*env)->GetDoubleArrayRegion(env, o, 0, 4, out);
  (*env)->DeleteLocalRef(env, a); (*env)->DeleteLocalRef(env, o);
}
static void j_surface(double out[8]) {
  JNIEnv *env = jenv();
  jdoubleArray o = (*env)->NewDoubleArray(env, 8);
  (*env)->CallStaticVoidMethod(env, g_sv, m_surface, o);
  check(env, "surface");
  (*env)->GetDoubleArrayRegion(env, o, 0, 8, out);
  (*env)->DeleteLocalRef(env, o);
}
static int j_present(const char *json, size_t n, double t) {
  JNIEnv *env = jenv();
  jbyteArray a = bytes(env, json, n);
  int r = (*env)->CallStaticIntMethod(env, g_sv, m_present, a, t);
  check(env, "present");
  (*env)->DeleteLocalRef(env, a);
  return r;
}
static int j_open_url(const char *u, size_t n) {
  JNIEnv *env = jenv();
  jbyteArray a = bytes(env, u, n);
  int r = (*env)->CallStaticIntMethod(env, g_sv, m_open_url, a);
  check(env, "open_url");
  (*env)->DeleteLocalRef(env, a);
  return r;
}
// A text field took the focus: the view becomes the platform's text editor (SwiftUIView.textFocus); what is typed comes
// back as event 5 (nativeText).
static void j_text_focus(int id, double x, double y, double w, double h, int flags, const char *text, size_t len) {
  JNIEnv *env = jenv();
  jbyteArray a = bytes(env, text, len);
  (*env)->CallStaticVoidMethod(env, g_sv, m_text_focus, id, x, y, w, h, flags, a);
  check(env, "text_input_focus");
  (*env)->DeleteLocalRef(env, a);
}
static void j_text_blur(int id) {
  JNIEnv *env = jenv();
  (*env)->CallStaticVoidMethod(env, g_sv, m_text_blur, id);
  check(env, "text_input_blur");
}
static void j_bitmap(const char *id, size_t il, int w, int h, int bpr, const uint8_t *data) {
  JNIEnv *env = jenv();
  jbyteArray a = bytes(env, id, il), d = bytes(env, (const char *)data, (size_t)bpr * (size_t)h);
  (*env)->CallStaticVoidMethod(env, g_sv, m_bitmap, a, w, h, bpr, d);
  check(env, "bitmap");
  (*env)->DeleteLocalRef(env, a); (*env)->DeleteLocalRef(env, d);
}
static void j_bitmap_release(const char *id, size_t il) {
  JNIEnv *env = jenv();
  jbyteArray a = bytes(env, id, il);
  (*env)->CallStaticVoidMethod(env, g_sv, m_bitmap_release, a);
  check(env, "bitmap_release");
  (*env)->DeleteLocalRef(env, a);
}
// HEIF images of asset catalogs (car.c): the platform's decoder (SwiftUIView.decodeHeif)
static uint8_t *j_heif(const uint8_t *file, size_t len, int *w, int *h, char *why, size_t whylen) {
  JNIEnv *env = jenv();
  jbyteArray a = bytes(env, (const char *)file, len);
  jbyteArray r = (*env)->CallStaticObjectMethod(env, g_sv, m_heif, a);
  (*env)->DeleteLocalRef(env, a);
  if ((*env)->ExceptionCheck(env)) { (*env)->ExceptionClear(env); snprintf(why, whylen, "the platform's decoder (BitmapFactory) threw"); return NULL; }
  if (!r) { snprintf(why, whylen, "the platform's decoder (BitmapFactory) could not decode it"); return NULL; }
  jsize n = (*env)->GetArrayLength(env, r); uint8_t hd[8];
  if (n < 8) { (*env)->DeleteLocalRef(env, r); snprintf(why, whylen, "the platform's decoder answered %d bytes", (int)n); return NULL; }
  (*env)->GetByteArrayRegion(env, r, 0, 8, (jbyte *)hd);
  *w = hd[0] << 24 | hd[1] << 16 | hd[2] << 8 | hd[3]; *h = hd[4] << 24 | hd[5] << 16 | hd[6] << 8 | hd[7];
  size_t px = (size_t)*w * (size_t)*h * 4;
  if ((size_t)n != 8 + px) { (*env)->DeleteLocalRef(env, r); snprintf(why, whylen, "the platform's decoder answered %d bytes for %dx%d", (int)n, *w, *h); return NULL; }
  uint8_t *o = malloc(px ? px : 1);
  (*env)->GetByteArrayRegion(env, r, 8, (jsize)px, (jbyte *)o);
  (*env)->DeleteLocalRef(env, r);
  return o;
}
static const swiftui_embedder jni_embedder = { j_measure, j_metrics, j_surface, j_present, j_open_url, j_text_focus, j_text_blur, j_bitmap, j_bitmap_release };
void jni_use_swiftui_embedder(void) { swiftui_set_embedder(&jni_embedder); car_set_heif_decoder(j_heif); }

// from the UI thread: touches (kind 1, time in uptimeMillis, which is CLOCK_MONOTONIC) and the others as they are
JNIEXPORT void JNICALL Java_lab_iosnative_SwiftUIView_nativeEvent(JNIEnv *env, jclass cls, jint kind, jdoubleArray jv) {
  (void)cls;
  double v[8] = { 0 };
  jsize n = jv ? (*env)->GetArrayLength(env, jv) : 0;
  if (n > 8) n = 8;
  if (n) (*env)->GetDoubleArrayRegion(env, jv, 0, n, v);
  if (kind == 1) v[3] -= swiftui_time_origin();
  swiftui_post_event(kind, v, n, NULL, 0);
}
// from the UI thread: the focused field's text (kind 0), its submit (1) or blur (2): event 5, as the lab's bridge sends it
JNIEXPORT void JNICALL Java_lab_iosnative_SwiftUIView_nativeText(JNIEnv *env, jclass cls, jint id, jint kind, jint s, jint e, jbyteArray jt) {
  (void)cls;
  jsize n = jt ? (*env)->GetArrayLength(env, jt) : 0;
  jbyte *t = n ? (*env)->GetByteArrayElements(env, jt, NULL) : NULL;
  double v[5] = { id, kind, s, e, n };
  swiftui_post_event(5, v, 5, (const char *)t, (size_t)n);
  if (t) (*env)->ReleaseByteArrayElements(env, jt, t, JNI_ABORT);
}
JNIEXPORT void JNICALL Java_lab_iosnative_SwiftUIView_nativeClose(JNIEnv *env, jclass cls) { (void)env; (void)cls; swiftui_close(); }
