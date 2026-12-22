// COM Object & VTable helper in WASM linear memory
export class ComFactory {
  constructor(mem, thunks) {
    this.mem = mem;
    this.thunks = thunks;
    this.vtables = new Map(); // ifaceName -> vtablePtr
    this.objects = new Map(); // objPtr -> jsObj
  }

  // Define a COM interface vtable once.
  // methods: array of { name, nArgs (excluding 'this'!), fn(self, mem) }
  defineInterface(ifaceName, methods) {
    const vtablePtr = this.mem.heapAlloc(methods.length * 4, true);
    for (let i = 0; i < methods.length; i++) {
      const m = methods[i];
      const nTotalArgs = (m ? (m.nArgs + 1) : 1); // +1 for 'this' pointer
      const thunkAddr = this.thunks.registerAnon(`${ifaceName}::${m ? m.name : 'slot' + i}`, () => {
        const selfPtr = this.mem.arg(0);
        const self = this.objects.get(selfPtr);
        let ret = 0;
        if (m && m.fn) {
          ret = m.fn(self, selfPtr);
        }
        if (ret !== '__NO_RET__') {
          this.mem.retStdcall(ret === undefined ? 0 : ret, nTotalArgs);
        }
      });
      this.mem.w32(vtablePtr + i * 4, thunkAddr);
    }
    this.vtables.set(ifaceName, vtablePtr);
    return vtablePtr;
  }

  createObject(ifaceName, state = {}, objSize = 16) {
    const vtablePtr = this.vtables.get(ifaceName);
    if (!vtablePtr) throw new Error(`Unknown COM interface: ${ifaceName}`);
    const objPtr = this.mem.heapAlloc(objSize, true);
    this.mem.w32(objPtr, vtablePtr);
    state._ptr = objPtr;
    state._iface = ifaceName;
    state._refCount = 1;
    this.objects.set(objPtr, state);
    return objPtr;
  }

  get(ptr) {
    return this.objects.get(ptr >>> 0) || null;
  }

  destroyObject(ptr) {
    ptr >>>= 0;
    if (!this.objects.has(ptr)) return false;
    this.objects.delete(ptr);
    this.mem.w32(ptr, 0);
    this.mem.heapFree(ptr);
    return true;
  }
}
