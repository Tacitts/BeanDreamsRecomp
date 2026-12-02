/* A small JNI implementation: enough of JNIEnv/JavaVM for the game's NativeInterface glue.
 * Java objects are host-side JObj handles. Calls into Java go to java_call(), which logs them
 * and (for now) returns neutral defaults; the platform layer will implement them. */
#include "rt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <SDL3/SDL.h>


typedef enum { J_CLASS, J_STRING, J_OBJECT, J_ARRAY, J_BUFFER } JKind;

typedef struct JObj {
    JKind kind;
    const char *cls;        /* class name (J_CLASS: itself) */
    char *str;              /* J_STRING: UTF-8 */
    char elem;              /* J_ARRAY: element type char (Z B C S I J F D L) */
    int64_t len;            /* J_ARRAY length / J_BUFFER capacity */
    void *data;             /* J_ARRAY elements / J_BUFFER address */
} JObj;

typedef struct JMethod {
    const char *cls, *name, *sig;
    int is_static;
    uint64_t calls;
} JMethod;

typedef RtJVal JVal;

static uint64_t H(JObj *o) { return (uint64_t)(uintptr_t)o; }
static JObj *O(uint64_t h) { return (JObj *)(uintptr_t)h; }

static JObj *new_obj(JKind k, const char *cls) {
    JObj *o = calloc(1, sizeof *o);
    o->kind = k;
    o->cls = cls;
    return o;
}

uint64_t rt_jni_new_string(const char *utf8) {
    JObj *o = new_obj(J_STRING, "java/lang/String");
    o->str = SDL_strdup(utf8 ? utf8 : "");
    return H(o);
}

/* ---------------------------------------------------------------- classes */

static struct { char *name; JObj *obj; } classes[256];
static int n_classes;
static SDL_Mutex *jni_lock;

static JObj *find_class(const char *name) {
    SDL_LockMutex(jni_lock);
    for (int i = 0; i < n_classes; i++)
        if (!strcmp(classes[i].name, name)) { SDL_UnlockMutex(jni_lock); return classes[i].obj; }
    JObj *o = new_obj(J_CLASS, NULL);
    o->cls = classes[n_classes].name = SDL_strdup(name);
    classes[n_classes++].obj = o;
    SDL_UnlockMutex(jni_lock);
    rt_log("JNI FindClass %s", name);
    return o;
}

static JObj *responder;
uint64_t rt_jni_responder(void) {
    if (!responder) responder = new_obj(J_OBJECT, "com/kumobius/android/INativeResponder");
    return H(responder);
}

/* ---------------------------------------------------------------- Java side (logged) */

static void describe_args(const char *sig, const JVal *a, char *out, size_t cap) {
    size_t n = 0;
    out[0] = 0;
    int i = 0;
    for (const char *p = sig + 1; *p && *p != ')'; i++) {
        char t = *p;
        char buf[256];
        if (t == 'L' || t == '[') {
            const char *start = p;
            while (*p == '[') p++;
            if (*p == 'L') p = strchr(p, ';');
            p++;
            JObj *o = O(a[i].j);
            if (!o) snprintf(buf, sizeof buf, "null");
            else if (o->kind == J_STRING) snprintf(buf, sizeof buf, "\"%.200s\"", o->str);
            else if (o->kind == J_ARRAY) snprintf(buf, sizeof buf, "%.*s[%lld]", (int)(p - start), start, (long long)o->len);
            else snprintf(buf, sizeof buf, "<%s>", o->cls ? o->cls : "?");
        } else {
            p++;
            if (t == 'F') snprintf(buf, sizeof buf, "%g", a[i].f);
            else if (t == 'D') snprintf(buf, sizeof buf, "%g", a[i].d);
            else if (t == 'Z') snprintf(buf, sizeof buf, "%s", a[i].j & 1 ? "true" : "false");
            else snprintf(buf, sizeof buf, "%lld", (long long)a[i].j);
        }
        n += (size_t)snprintf(out + n, n < cap ? cap - n : 0, "%s%s", i ? ", " : "", buf);
        if (n >= cap) break;
    }
}

static char ret_type(const char *sig) { return strchr(sig, ')')[1]; }

const char *rt_jni_string(uint64_t h) {
    JObj *o = O(h);
    return o && o->kind == J_STRING ? o->str : "";
}

int rt_jni_array_len(uint64_t h) {
    JObj *o = O(h);
    return o && o->kind == J_ARRAY ? (int)o->len : 0;
}

uint64_t rt_jni_array_get(uint64_t h, int i) {
    JObj *o = O(h);
    return o && o->kind == J_ARRAY && o->elem == 'L' && i >= 0 && i < o->len ? ((uint64_t *)o->data)[i] : 0;
}

/* Calls into Java go to the platform layer (platform.c); unhandled ones are logged. */
static JVal java_call(JMethod *m, JObj *self, const JVal *args) {
    (void)self;
    m->calls++;
    JVal r = {0};
    int handled = rt_java_dispatch(m->name, m->sig, args, &r);
    if (rt_verbose || (!handled && m->calls <= 3)) {
        char desc[1024];
        describe_args(m->sig, args, desc, sizeof desc);
        rt_log("JAVA %s%s.%s(%s)%s", handled ? "" : "(unhandled) ", m->cls, m->name, desc,
               !handled && m->calls == 3 && !rt_verbose ? "  [further calls not logged]" : "");
    }
    size_t sl = strlen(m->sig);
    if (ret_type(m->sig) == 'L' && !r.j && sl >= 18 && !strcmp(m->sig + sl - 18, "Ljava/lang/String;"))
        r.j = rt_jni_new_string("");
    return r;
}

/* ---------------------------------------------------------------- argument decoding */

static int parse_args(const char *sig, CPU *c, int variant, int first, JVal *out) {
    /* variant 0: '...' (registers/stack), 1: va_list at x[first], 2: jvalue* at x[first] */
    RtArgs a;
    if (variant == 0) rt_args_regs(&a, c, first, 0);
    else if (variant == 1) rt_args_valist(&a, c, c->x[first]);
    const JVal *arr = variant == 2 ? PTR(c->x[first]) : NULL;
    int n = 0;
    for (const char *p = sig + 1; *p && *p != ')'; n++) {
        char t = *p;
        if (t == '[') { while (*p == '[') p++; if (*p == 'L') p = strchr(p, ';'); p++; t = 'L'; }
        else if (t == 'L') { p = strchr(p, ';') + 1; }
        else p++;
        if (arr) { out[n] = arr[n]; continue; }
        if (t == 'F') out[n].f = (float)rt_arg_double(&a);       /* floats are promoted in varargs */
        else if (t == 'D') out[n].d = rt_arg_double(&a);
        else out[n].j = rt_arg_int(&a);
    }
    return n;
}

static void set_ret(CPU *c, char rt, JVal v) {
    if (rt == 'F') { V128 t = {0}; t.f[0] = v.f; c->v[0] = t; }
    else if (rt == 'D') { V128 t = {0}; t.fd[0] = v.d; c->v[0] = t; }
    else c->x[0] = v.j;
}

/* ---------------------------------------------------------------- JNIEnv function table */

static const char *jni_names[233];
static uint64_t jni_table[233];
static uint64_t jni_env_obj[1];   /* JNIEnv: pointer to the function table */
static uint64_t vm_table[8];
static uint64_t vm_obj[1];

static void init_names(void) {
    static const char *named[][2] = {
        {"4", "GetVersion"}, {"6", "FindClass"}, {"10", "GetSuperclass"}, {"11", "IsAssignableFrom"},
        {"13", "Throw"}, {"14", "ThrowNew"}, {"15", "ExceptionOccurred"}, {"16", "ExceptionDescribe"},
        {"17", "ExceptionClear"}, {"18", "FatalError"}, {"19", "PushLocalFrame"}, {"20", "PopLocalFrame"},
        {"21", "NewGlobalRef"}, {"22", "DeleteGlobalRef"}, {"23", "DeleteLocalRef"}, {"24", "IsSameObject"},
        {"25", "NewLocalRef"}, {"26", "EnsureLocalCapacity"}, {"27", "AllocObject"}, {"28", "NewObject"},
        {"29", "NewObjectV"}, {"30", "NewObjectA"}, {"31", "GetObjectClass"}, {"32", "IsInstanceOf"},
        {"33", "GetMethodID"}, {"94", "GetFieldID"}, {"113", "GetStaticMethodID"}, {"144", "GetStaticFieldID"},
        {"163", "NewString"}, {"164", "GetStringLength"}, {"165", "GetStringChars"}, {"166", "ReleaseStringChars"},
        {"167", "NewStringUTF"}, {"168", "GetStringUTFLength"}, {"169", "GetStringUTFChars"},
        {"170", "ReleaseStringUTFChars"}, {"171", "GetArrayLength"}, {"172", "NewObjectArray"},
        {"173", "GetObjectArrayElement"}, {"174", "SetObjectArrayElement"}, {"215", "RegisterNatives"},
        {"216", "UnregisterNatives"}, {"217", "MonitorEnter"}, {"218", "MonitorExit"}, {"219", "GetJavaVM"},
        {"220", "GetStringRegion"}, {"221", "GetStringUTFRegion"}, {"222", "GetPrimitiveArrayCritical"},
        {"223", "ReleasePrimitiveArrayCritical"}, {"224", "GetStringCritical"}, {"225", "ReleaseStringCritical"},
        {"226", "NewWeakGlobalRef"}, {"227", "DeleteWeakGlobalRef"}, {"228", "ExceptionCheck"},
        {"229", "NewDirectByteBuffer"}, {"230", "GetDirectBufferAddress"}, {"231", "GetDirectBufferCapacity"},
        {"232", "GetObjectRefType"},
    };
    static const char *types[] = {"Object", "Boolean", "Byte", "Char", "Short", "Int", "Long", "Float", "Double", "Void"};
    static const char *ptypes[] = {"Boolean", "Byte", "Char", "Short", "Int", "Long", "Float", "Double"};
    static char buf[233][48];
    for (int i = 0; i < 233; i++) jni_names[i] = "reserved";
    for (size_t k = 0; k < sizeof named / sizeof *named; k++) jni_names[atoi(named[k][0])] = named[k][1];
    for (int t = 0; t < 10; t++)
        for (int v = 0; v < 3; v++) {
            const char *sfx = v == 0 ? "" : v == 1 ? "V" : "A";
            snprintf(buf[34 + t * 3 + v], 48, "Call%sMethod%s", types[t], sfx);
            snprintf(buf[64 + t * 3 + v], 48, "CallNonvirtual%sMethod%s", types[t], sfx);
            snprintf(buf[114 + t * 3 + v], 48, "CallStatic%sMethod%s", types[t], sfx);
            jni_names[34 + t * 3 + v] = buf[34 + t * 3 + v];
            jni_names[64 + t * 3 + v] = buf[64 + t * 3 + v];
            jni_names[114 + t * 3 + v] = buf[114 + t * 3 + v];
        }
    for (int t = 0; t < 9; t++) {
        snprintf(buf[95 + t], 48, "Get%sField", types[t]);  jni_names[95 + t] = buf[95 + t];
        snprintf(buf[104 + t], 48, "Set%sField", types[t]); jni_names[104 + t] = buf[104 + t];
        snprintf(buf[145 + t], 48, "GetStatic%sField", types[t]); jni_names[145 + t] = buf[145 + t];
        snprintf(buf[154 + t], 48, "SetStatic%sField", types[t]); jni_names[154 + t] = buf[154 + t];
    }
    for (int t = 0; t < 8; t++) {
        snprintf(buf[175 + t], 48, "New%sArray", ptypes[t]); jni_names[175 + t] = buf[175 + t];
        snprintf(buf[183 + t], 48, "Get%sArrayElements", ptypes[t]); jni_names[183 + t] = buf[183 + t];
        snprintf(buf[191 + t], 48, "Release%sArrayElements", ptypes[t]); jni_names[191 + t] = buf[191 + t];
        snprintf(buf[199 + t], 48, "Get%sArrayRegion", ptypes[t]); jni_names[199 + t] = buf[199 + t];
        snprintf(buf[207 + t], 48, "Set%sArrayRegion", ptypes[t]); jni_names[207 + t] = buf[207 + t];
    }
}

static const char PRIM[] = "ZBCSIJFD";
static const int PRIM_SIZE[] = {1, 1, 2, 2, 4, 8, 4, 8};

static void jni_dispatch(CPU *c, int i) {
    /* x0 = JNIEnv*, arguments from x1 */
    if (i >= 34 && i <= 143 && !(i >= 94 && i <= 113)) {          /* Call*Method family */
        int base = i >= 114 ? 114 : i >= 64 ? 64 : 34;
        int variant = (i - base) % 3;
        JMethod *m = PTR(i >= 64 && i < 94 ? c->x[3] : c->x[2]);
        JObj *self = base == 114 ? NULL : O(c->x[1]);
        int first = base == 64 ? 4 : 3;
        JVal args[32] = {0};
        parse_args(m->sig, c, variant, first, args);
        JVal r = java_call(m, self, args);
        set_ret(c, ret_type(m->sig), r);
        return;
    }
    if (i >= 175 && i <= 182) {                                   /* New<Prim>Array */
        int t = i - 175;
        JObj *o = new_obj(J_ARRAY, NULL);
        o->elem = PRIM[t];
        o->len = (int64_t)(int32_t)c->x[1];
        o->data = calloc((size_t)o->len + 1, (size_t)PRIM_SIZE[t]);
        RET(H(o));
        return;
    }
    if (i >= 183 && i <= 190) { if (c->x[2]) *(uint8_t *)PTR(c->x[2]) = 0; RET(O(c->x[1])->data); return; }
    if (i >= 191 && i <= 198) return;                             /* Release<Prim>ArrayElements */
    if (i >= 199 && i <= 214) {                                   /* Get/Set<Prim>ArrayRegion */
        int t = (i - 199) % 8, set = i >= 207;
        JObj *o = O(c->x[1]);
        size_t sz = (size_t)PRIM_SIZE[t], start = c->x[2], len = c->x[3];
        uint8_t *arr = (uint8_t *)o->data + start * sz, *buf = PTR(c->x[4]);
        if (set) memcpy(arr, buf, len * sz); else memcpy(buf, arr, len * sz);
        return;
    }
    switch (i) {
    case 4: RET(0x00010006); return;                                  /* JNI 1.6 */
    case 6: RET(H(find_class(PTR(c->x[1])))); return;                 /* FindClass */
    case 15: case 228: RET(0); return;                                /* ExceptionOccurred / ExceptionCheck */
    case 16: case 17: return;                                         /* ExceptionDescribe / Clear */
    case 18: rt_fatal("JNI FatalError: %s", (const char *)PTR(c->x[1]));
    case 19: case 26: RET(0); return;                                 /* PushLocalFrame / EnsureLocalCapacity */
    case 20: RET(c->x[1]); return;                                    /* PopLocalFrame */
    case 21: case 25: case 226: RET(c->x[1]); return;                 /* New*Ref: handles are permanent */
    case 22: case 23: case 227: return;                               /* Delete*Ref */
    case 24: RET(c->x[1] == c->x[2]); return;                         /* IsSameObject */
    case 31: {                                                        /* GetObjectClass */
        JObj *o = O(c->x[1]);
        RET(H(find_class(o && o->cls ? o->cls : "java/lang/Object")));
        return;
    }
    case 32: RET(1); return;                                          /* IsInstanceOf */
    case 33: case 113: {                                              /* GetMethodID / GetStaticMethodID */
        JMethod *m = calloc(1, sizeof *m);
        JObj *cl = O(c->x[1]);
        m->cls = cl && cl->cls ? cl->cls : "?";
        m->name = SDL_strdup(PTR(c->x[2]));
        m->sig = SDL_strdup(PTR(c->x[3]));
        m->is_static = i == 113;
        RET(m);
        return;
    }
    case 94: case 144: {                                              /* GetFieldID / GetStaticFieldID */
        rt_log("JNI %s %s.%s %s", jni_names[i], O(c->x[1])->cls, (const char *)PTR(c->x[2]), (const char *)PTR(c->x[3]));
        JMethod *m = calloc(1, sizeof *m);
        m->name = SDL_strdup(PTR(c->x[2]));
        m->sig = SDL_strdup(PTR(c->x[3]));
        RET(m);
        return;
    }
    case 167: RET(rt_jni_new_string(PTR(c->x[1]))); return;          /* NewStringUTF */
    case 164: case 168: {                                             /* GetStringLength / GetStringUTFLength */
        JObj *o = O(c->x[1]);
        RET(o && o->str ? strlen(o->str) : 0);
        return;
    }
    case 169: case 224: {                                             /* GetStringUTFChars / GetStringCritical */
        JObj *o = O(c->x[1]);
        if (c->x[2]) *(uint8_t *)PTR(c->x[2]) = 0;
        RET(o && o->str ? o->str : "");
        return;
    }
    case 170: case 225: case 166: return;                             /* Release... */
    case 221: {                                                       /* GetStringUTFRegion */
        JObj *o = O(c->x[1]);
        memcpy(PTR(c->x[4]), o->str + c->x[2], c->x[3]);
        ((char *)PTR(c->x[4]))[c->x[3]] = 0;
        return;
    }
    case 171: RET(O(c->x[1])->len); return;                           /* GetArrayLength */
    case 172: {                                                       /* NewObjectArray */
        JObj *o = new_obj(J_ARRAY, NULL);
        o->elem = 'L';
        o->len = (int64_t)(int32_t)c->x[1];
        o->data = calloc((size_t)o->len + 1, 8);
        for (int64_t k = 0; k < o->len; k++) ((uint64_t *)o->data)[k] = c->x[3];
        RET(H(o));
        return;
    }
    case 173: RET(((uint64_t *)O(c->x[1])->data)[c->x[2]]); return;  /* GetObjectArrayElement */
    case 174: ((uint64_t *)O(c->x[1])->data)[c->x[2]] = c->x[3]; return;
    case 217: case 218: RET(0); return;                               /* MonitorEnter / Exit */
    case 219: *(uint64_t *)PTR(c->x[1]) = (uint64_t)(uintptr_t)vm_obj; RET(0); return;   /* GetJavaVM */
    case 222: { JObj *o = O(c->x[1]); if (c->x[2]) *(uint8_t *)PTR(c->x[2]) = 0; RET(o->data); return; }
    case 223: return;
    case 229: {                                                       /* NewDirectByteBuffer */
        JObj *o = new_obj(J_BUFFER, "java/nio/ByteBuffer");
        o->data = PTR(c->x[1]);
        o->len = (int64_t)c->x[2];
        RET(H(o));
        return;
    }
    case 230: RET(O(c->x[1])->data); return;
    case 231: RET(O(c->x[1])->len); return;
    case 232: RET(2); return;                                         /* JNIGlobalRefType */
    }
    rt_fatal("JNI function %s (#%d) is not implemented (lr %s)", jni_names[i], i, rt_symbol_name(c->x[30]));
}

#define JF(n) static void jni_##n(CPU *c) { jni_dispatch(c, n); }
#define JD(b) JF(b##0) JF(b##1) JF(b##2) JF(b##3) JF(b##4) JF(b##5) JF(b##6) JF(b##7) JF(b##8) JF(b##9)
JF(0) JF(1) JF(2) JF(3) JF(4) JF(5) JF(6) JF(7) JF(8) JF(9)
JD(1) JD(2) JD(3) JD(4) JD(5) JD(6) JD(7) JD(8) JD(9) JD(10) JD(11) JD(12) JD(13) JD(14) JD(15) JD(16) JD(17)
JD(18) JD(19) JD(20) JD(21) JD(22) JF(230) JF(231) JF(232)
#define JP(n) jni_##n,
#define JPD(b) JP(b##0) JP(b##1) JP(b##2) JP(b##3) JP(b##4) JP(b##5) JP(b##6) JP(b##7) JP(b##8) JP(b##9)
static const bdr_fn jni_fns[233] = {
    JP(0) JP(1) JP(2) JP(3) JP(4) JP(5) JP(6) JP(7) JP(8) JP(9)
    JPD(1) JPD(2) JPD(3) JPD(4) JPD(5) JPD(6) JPD(7) JPD(8) JPD(9) JPD(10) JPD(11) JPD(12) JPD(13) JPD(14)
    JPD(15) JPD(16) JPD(17) JPD(18) JPD(19) JPD(20) JPD(21) JPD(22) JP(230) JP(231) JP(232)
};

/* ---------------------------------------------------------------- JavaVM */

static void vm_get_env(CPU *c) {           /* GetEnv(vm, void **env, version) */
    *(uint64_t *)PTR(c->x[1]) = rt_jni_env();
    RET(0);
}
static void vm_attach(CPU *c) {            /* AttachCurrentThread(vm, JNIEnv **env, args) */
    *(uint64_t *)PTR(c->x[1]) = rt_jni_env();
    RET(0);
}
static void vm_detach(CPU *c) { RET(0); }

void rt_jni_init(void) {
    jni_lock = SDL_CreateMutex();
    init_names();
    for (int i = 0; i < 233; i++) jni_table[i] = rt_thunk(jni_fns[i], jni_names[i]);
    jni_env_obj[0] = (uint64_t)(uintptr_t)jni_table;
    vm_table[4] = rt_thunk(vm_attach, "AttachCurrentThread");
    vm_table[5] = rt_thunk(vm_detach, "DetachCurrentThread");
    vm_table[6] = rt_thunk(vm_get_env, "GetEnv");
    vm_table[7] = rt_thunk(vm_attach, "AttachCurrentThreadAsDaemon");
    vm_obj[0] = (uint64_t)(uintptr_t)vm_table;
}

uint64_t rt_jni_env(void) { return (uint64_t)(uintptr_t)jni_env_obj; }
uint64_t rt_jni_vm(void) { return (uint64_t)(uintptr_t)vm_obj; }
