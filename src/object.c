#include "include/object.h"
#include "include/memory.h"
#include "include/table.h"
#include "include/value.h"
#include "include/vm.h"
#include <stdio.h>

#define ALLOCATE_OBJ(type, objectType) (type*) allocateObject(sizeof(type), objectType)

static Obj* allocateObject(size_t size, ObjType type) {
    Obj* object = (Obj*) reallocate(NULL, 0, size);
    object->type = type;
    object->isMarked = false;
    object->next = vm.objects;
    vm.objects = object;
#ifdef DEBUG_LOG_GC
    printf("%p allocate %zu for %d\n", (void*) object, size, type);
#endif
    return object;
}

ObjBoundMethod* newBoundMethod(Value receiver, ObjClosure* method) {
    ObjBoundMethod* bound = ALLOCATE_OBJ(ObjBoundMethod, OBJ_BOUND_METHOD);
    bound->receiver = receiver;
    bound->method = method;
    return bound;
}

ObjClass* newClass(ObjString* name) {
    ObjClass* klass = ALLOCATE_OBJ(ObjClass, OBJ_CLASS);
    klass->name = name;
    initTable(&klass->methods);
    return klass;
}

ObjNativeInstance* newNativeInstance(ObjNativeClass* klass, void* data) {
    ObjNativeInstance* instance = ALLOCATE_OBJ(ObjNativeInstance, OBJ_NATIVE_INSTANCE);
    instance->klass = klass;
    instance->data = data;
    return instance;
}

ObjClosure* newClosure(ObjFunction* function) {
    ObjUpvalue** upvalues = ALLOCATE(ObjUpvalue*, function->upvalueCount);
    for (int i = 0; i < function->upvalueCount; i++) {
        upvalues[i] = NULL;
    }
    ObjClosure* closure = ALLOCATE_OBJ(ObjClosure, OBJ_CLOSURE);
    closure->function = function;
    closure->upvalues = upvalues;
    closure->upvalueCount = function->upvalueCount;
    return closure;
}

ObjFunction* newFunction(void) {
    ObjFunction* function = ALLOCATE_OBJ(ObjFunction, OBJ_FUNCTION);
    function->arity = 0;
    function->upvalueCount = 0;
    function->name = NULL;
    function->module = vm.currentModule;
    initChunk(&function->chunk);
    return function;
}

ObjInstance* newInstance(ObjClass* klass) {
    ObjInstance* instance = ALLOCATE_OBJ(ObjInstance, OBJ_INSTANCE);
    instance->klass = klass;
    initTable(&instance->fields);
    return instance;
}

ObjNative* newNative(NativeFn function, int arity) {
    ObjNative* native = ALLOCATE_OBJ(ObjNative, OBJ_NATIVE);
    native->function = function;
    native->arity = arity;
    return native;
}

static ObjString* allocateString(char* chars, int length, uint32_t hash) {
    ObjString* string = ALLOCATE_OBJ(ObjString, OBJ_STRING);
    string->length = length;
    string->chars = chars;
    string->hash = hash;
    push(OBJ_VAL(string));
    tableSet(&vm.strings, string, NIL_VAL);
    pop();
    return string;
}

static uint32_t hashString(const char* key, int length) {
    uint32_t hash = 2166136261u;
    for (int i = 0; i < length; i++) {
        hash ^= (uint8_t) key[i];
        hash *= 16777619;
    }
    return hash;
}

ObjString* takeString(char* chars, int length) {
    uint32_t hash = hashString(chars, length);
    ObjString* interned = tableFindString(&vm.strings, chars, length, hash);
    if (interned != NULL) {
        FREE_ARRAY(char, chars, length + 1);
        return interned;
    }
    return allocateString(chars, length, hash);
}

ObjString* copyString(const char* chars, int length) {
    uint32_t hash = hashString(chars, length);
    ObjString* interned = tableFindString(&vm.strings, chars, length, hash);
    if (interned != NULL) {
        return interned;
    }
    char* heapChars = ALLOCATE(char, length + 1);
    memcpy(heapChars, chars, (size_t) length);
    heapChars[length] = '\0';
    return allocateString(heapChars, length, hash);
}

ObjUpvalue* newUpvalue(Value* slot) {
    ObjUpvalue* upvalue = ALLOCATE_OBJ(ObjUpvalue, OBJ_UPVALUE);
    upvalue->closed = NIL_VAL;
    upvalue->location = slot;
    upvalue->next = NULL;
    return upvalue;
}

ObjList* newList(void) {
    ObjList* list = ALLOCATE_OBJ(ObjList, OBJ_LIST);
    initValueArray(&list->elements);
    return list;
}

ObjMap* newMap(void) {
    ObjMap* map = ALLOCATE_OBJ(ObjMap, OBJ_MAP);
    initTable(&map->items);
    return map;
}

ObjModule* newModule(ObjString* name) {
    ObjModule* module = ALLOCATE_OBJ(ObjModule, OBJ_MODULE);
    module->name = name;
    initTable(&module->exports);
    return module;
}

static void printFunction(ObjFunction* function) {
    if (function->module != NULL && function->name == NULL) {
        printf("<module %s>", function->module->name->chars);
        return;
    }
    if (function->name == NULL) {
        printf("<script>");
        return;
    }
    printf("<fn %s>", function->name->chars);
}

void printObject(Value value) {
    switch (OBJ_TYPE(value)) {
    case OBJ_STRING: {
        printf("%s", AS_CSTRING(value));
        break;
    }
    case OBJ_UPVALUE: {
        printf("upvalue");
        break;
    }
    case OBJ_FUNCTION: {
        printFunction(AS_FUNCTION(value));
        break;
    }
    case OBJ_NATIVE: {
        printf("<native fn>");
        break;
    }
    case OBJ_CLOSURE: {
        printFunction(AS_CLOSURE(value)->function);
        break;
    }
    case OBJ_CLASS: {
        printf("<class %s>", AS_CLASS(value)->name->chars);
        break;
    }
    case OBJ_INSTANCE: {
        printf("%s instance", AS_INSTANCE(value)->klass->name->chars);
        break;
    }
    case OBJ_BOUND_METHOD: {
        printFunction(AS_BOUND_METHOD(value)->method->function);
        break;
    }
    case OBJ_NATIVE_CLASS: {
        printf("<native class %s>", AS_NATIVE_CLASS(value)->name);
        break;
    }
    case OBJ_NATIVE_INSTANCE: {
        printf("<native instance of %s>", AS_NATIVE_INSTANCE(value)->klass->name);
        break;
    }
    case OBJ_LIST: {
        ObjList* list = AS_LIST(value);
        printf("[");
        for (int i = 0; i < list->elements.count; i++) {
            printValue(list->elements.values[i]);
            if (i < list->elements.count - 1) {
                printf(", ");
            }
        }
        printf("]");
        break;
    }
    case OBJ_MAP: {
        ObjMap* map = AS_MAP(value);
        printf("{");
        bool first = true;
        for (int i = 0; i < map->items.capacity; i++) {
            Entry* entry = &map->items.entries[i];
            if (entry->key == NULL)
                continue;
            if (!first)
                printf(", ");
            printf("\"%s\": ", entry->key->chars);
            printValue(entry->value);
            first = false;
        }
        printf("}");
        break;
    }
    case OBJ_MODULE: {
        printf("<module %s>", AS_MODULE(value)->name->chars);
    }
    }
}

ObjString* valueToString(Value value) {
    if (IS_STRING(value)) {
        return AS_STRING(value);
    }
    char buf[128];
    int len = 0;
    if (IS_NUMBER(value)) {
        len = snprintf(buf, sizeof(buf), "%g", AS_NUMBER(value));
    } else if (IS_BOOL(value)) {
        len = snprintf(buf, sizeof(buf), "%s", AS_BOOL(value) ? "true" : "false");
    } else if (IS_NIL(value)) {
        len = snprintf(buf, sizeof(buf), "nil");
    } else if (IS_OBJ(value)) {
        switch (OBJ_TYPE(value)) {
        case OBJ_CLASS:
            len = snprintf(buf, sizeof(buf), "<class %s>", AS_CLASS(value)->name->chars);
            break;
        case OBJ_INSTANCE:
            len = snprintf(buf, sizeof(buf), "%s instance", AS_INSTANCE(value)->klass->name->chars);
            break;
        case OBJ_FUNCTION: {
            ObjFunction* fn = AS_FUNCTION(value);
            len = snprintf(buf, sizeof(buf), fn->name ? "<fn %s>" : "<script>",
                           fn->name ? fn->name->chars : "");
            break;
        }
        case OBJ_CLOSURE: {
            ObjFunction* fn = AS_CLOSURE(value)->function;
            len = snprintf(buf, sizeof(buf), fn->name ? "<fn %s>" : "<script>",
                           fn->name ? fn->name->chars : "");
            break;
        }
        case OBJ_NATIVE:
            len = snprintf(buf, sizeof(buf), "<native fn>");
            break;
        default:
            len = snprintf(buf, sizeof(buf), "<object>");
            break;
        }
    }
    return copyString(buf, len);
}
