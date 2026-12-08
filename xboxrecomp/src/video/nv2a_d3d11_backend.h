#ifndef XBOXRECOMP_NV2A_D3D11_BACKEND_H
#define XBOXRECOMP_NV2A_D3D11_BACKEND_H

/* Hardware D3D11 render back end for the pushbuffer executor (nv2a_backend.h).
 * Opt-in via RECOMP_GPU_BACKEND=d3d11 (or disabled with RECOMP_GPU_BACKEND=cpu). */
int  nv2a_d3d11_backend_enabled(void);
int  nv2a_d3d11_backend_active(void);
void nv2a_d3d11_backend_init(void);
void nv2a_d3d11_backend_shutdown(void);

#endif
