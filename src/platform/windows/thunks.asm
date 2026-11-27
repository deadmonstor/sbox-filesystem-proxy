; Preserve argument registers around the lazy resolver, then tail-jump without needing the export's signature.

EXTERN ProxyResolve:PROC
EXTERN g_proxyTargets:QWORD

PROXY_THUNK MACRO name, index
	LOCAL slow
name PROC
	mov rax, qword ptr [g_proxyTargets + index * 8]
	test rax, rax
	jz slow
	jmp rax
slow:
	push rcx
	push rdx
	push r8
	push r9
	sub rsp, 68h                        ; entry rsp is 8 mod 16; four pushes plus 68h leaves it 16-aligned
	movdqu xmmword ptr [rsp + 20h], xmm0
	movdqu xmmword ptr [rsp + 30h], xmm1
	movdqu xmmword ptr [rsp + 40h], xmm2
	movdqu xmmword ptr [rsp + 50h], xmm3
	mov ecx, index
	call ProxyResolve
	movdqu xmm0, xmmword ptr [rsp + 20h]
	movdqu xmm1, xmmword ptr [rsp + 30h]
	movdqu xmm2, xmmword ptr [rsp + 40h]
	movdqu xmm3, xmmword ptr [rsp + 50h]
	add rsp, 68h
	pop r9
	pop r8
	pop rdx
	pop rcx
	jmp rax
name ENDP
ENDM

.code

; Order matches ExportNames in proxy.cpp.
PROXY_THUNK ProxyThunk_CreateInterface, 0
PROXY_THUNK ProxyThunk_BinaryProperties_GetValue, 1
PROXY_THUNK ProxyThunk_GetResourceManifestCount, 2
PROXY_THUNK ProxyThunk_GetResourceManifests, 3
PROXY_THUNK ProxyThunk_InstallSchemaBindings, 4

END
