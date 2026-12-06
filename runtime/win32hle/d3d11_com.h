/*
 * d3d11_com.h - the COM plumbing Direct3D 11 (d3d11.c) and DXGI (dxgi.c)
 * share.
 *
 * A guest object is 16 bytes of guest memory: its vtable, its count (the
 * guest's references), and the host's record of it, which begins with a
 * com_head. A vtable is made from the interface's method order
 * (d3d11_vtables.h, read from the SDK's headers) and a table of the methods
 * done here: one that is not done says its name once and returns E_NOTIMPL,
 * taking its arguments off the stack (the order table counts them), so a
 * game that calls it goes on.
 *
 * An object the guest releases to nothing is not freed at once: views hold
 * their resources, the context holds what is bound, a swap chain its back
 * buffer (com_head.held), and the immediate context may still have it bound.
 * It is freed at a present once none of that is so.
 */
#ifndef D3D11_COM_H
#define D3D11_COM_H

#include <stdint.h>
#include "win32hle.h"
#include "d3d11_priv.h"
#include "d3d11_vtables.h"

#define S_OK_                   0u
#define S_FALSE_                1u
#define E_NOTIMPL_              0x80004001u
#define E_NOINTERFACE__         0x80004002u
#define E_POINTER_              0x80004003u
#define E_FAIL__                0x80004005u
#define E_INVALIDARG_           0x80070057u
#define E_OUTOFMEMORY_          0x8007000Eu
#define DXGI_ERROR_NOT_FOUND_   0x887A0002u
#define DXGI_ERROR_MORE_DATA_   0x887A0003u
#define DXGI_ERROR_UNSUPPORTED_ 0x887A0004u
#define DXGI_ERROR_WAS_STILL_DRAWING_ 0x887A000Au
#define DXGI_ERROR_FRAME_STATISTICS_DISJOINT_ 0x887A000Bu

typedef struct com_priv { uint8_t guid[16]; uint32_t size, unk; uint8_t *data; struct com_priv *next; } com_priv;
typedef struct com_head {
    uint32_t self;                  /* the guest's object */
    int kind;                       /* the record's (d3d11.c's K_*, dxgi.c's) */
    int held;                       /* references from other objects: views, a swap chain, the bound state */
    int dead;                       /* the guest's count reached nothing */
    com_priv *priv;                 /* SetPrivateData's */
    void (*free)(struct com_head *);
    struct com_head *next_dead;
} com_head;

#define COM_HOST(obj)  (*(void **)hle_ptr((obj) + 8))
#define COM_COUNT(obj) MEM32((obj) + 4)

typedef struct { const char *name; recomp_func_t fn; } com_method;
/* A vtable: the order of an interface, the methods done (a list ending with a NULL name). */
uint32_t com_vtable(const char *iface, const com_slot *order, int n, const com_method *done);
#define COM_VT(iface, done) com_vtable(#iface, vt_##iface, VT_SLOTS(vt_##iface), done)
/* A guest object for a host record (head->self set). */
uint32_t com_new(uint32_t vt, com_head *h, int kind);
/* The host record behind a guest object, if it is one of ours of a kind in the mask (1 << kind). */
com_head *com_of(uint32_t obj, uint32_t kinds);
int com_is(uint32_t iid_va, const uint8_t *iid);            /* the guest's IID (at iid_va) is this one */
/* The guest's references: AddRef; Release (at nothing, the object is dead: freed when nothing holds it). */
uint32_t com_addref(uint32_t obj);
uint32_t com_release(uint32_t obj);
void com_hold(com_head *h);                                  /* another object holds this one */
void com_let_go(com_head *h);
void com_free_dead(int (*bound)(const com_head *));         /* free what is dead and not bound */
/* SetPrivateData, SetPrivateDataInterface, GetPrivateData of any object (this, guid, ...). */
void com_SetPrivateData(void);
void com_SetPrivateDataInterface(void);
void com_GetPrivateData(void);
void com_AddRef(void);
void com_Release(void);
/* Writes a pointer to an object, with a reference (out may be 0: not written). */
void com_out(uint32_t out, uint32_t obj);

/* ---- what DXGI and Direct3D 11 ask of each other ---- */
/* d3d11.c */
int      d3d11_open(void);                                   /* the backend open: 0 */
const gfx_backend *d3d11_backend(void);                      /* (NULL until then) */
uint32_t d3d11_device(void);                                 /* the device (guest object), 0 none */
uint32_t d3d11_dxgi_device(void);                            /* its IDXGIDevice face */
/* A Texture2D a swap chain draws into and shows (held by the swap chain). */
uint32_t d3d11_back_buffer(uint32_t w, uint32_t h, uint32_t fmt, d3d11_resource **res);
void     d3d11_frame_done(void);                             /* after a present: the dead freed */
/* dxgi.c */
uint32_t dxgi_factory(void);                                 /* a factory (with a reference), made the first time */
uint32_t dxgi_adapter(void);                                 /* the adapter (no reference) */
/* Creates a swap chain on the device (desc: DXGI_SWAP_CHAIN_DESC in guest memory): 0 or an HRESULT. */
uint32_t dxgi_swap_chain_new(uint32_t desc, uint32_t *out);

#endif /* D3D11_COM_H */
