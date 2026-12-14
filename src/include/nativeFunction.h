#include "object.h"

// general utils
bool clockNative(int argCount, Value* args, Value* result);
bool inputNative(int argCount, Value* args, Value* result);

extern ObjNativeClass fileClass;
extern const NativeMethod listMethods[];
extern const NativeMethod mapMethods[];
extern const NativeMethod stringMethods[];
