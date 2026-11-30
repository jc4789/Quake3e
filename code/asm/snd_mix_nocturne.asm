; Nocturne の関数の呼び方（docs/nocturne-native-abi.md の §0）で書いた S_WriteLinearBlastStereo16_SSE_x64。
; void S_WriteLinearBlastStereo16_SSE_x64( int *src, short *dst, int count )
; 引数は src が rax、dst が rdx、count が edi で、本体もこのレジスターのまま進める。作業用の rcx と rsi は呼び出しで
; 壊れる値なので保存しない。MMX を使い、出口で emms を実行して MMX のレジスターを空にする。
bits 64
default rel
section .text

global S_WriteLinearBlastStereo16_SSE_x64:function
S_WriteLinearBlastStereo16_SSE_x64:
	test edi, edi
	jz .exit
	mov ecx, eax
	and ecx, 63
	jz .main
	and ecx, 3
	jnz .tail
	shr ecx, 2
	not ecx
	add ecx, 17
.clamp1:
	mov esi, [rax]
	sar esi, 8
	cmp esi, 32767
	jg .high1
	cmp esi, -32768
	jnl .done1
	mov esi, -32768
	jmp .done1
.high1:
	mov esi, 32767
.done1:
	mov [rdx], si
	add rax, 4
	add rdx, 2
	dec edi
	jz .exit
	dec ecx
	jnz .clamp1
.main:
	mov ecx, edi
	shr ecx, 4
	jz .tail
	and edi, 15
.again:
	movq mm0, qword [rax + 0]
	movq mm1, qword [rax + 8]
	movq mm2, qword [rax + 16]
	movq mm3, qword [rax + 24]
	movq mm4, qword [rax + 32]
	movq mm5, qword [rax + 40]
	movq mm6, qword [rax + 48]
	movq mm7, qword [rax + 56]
	psrad mm0, 8
	psrad mm1, 8
	psrad mm2, 8
	psrad mm3, 8
	psrad mm4, 8
	psrad mm5, 8
	psrad mm6, 8
	psrad mm7, 8
	packssdw mm0, mm1
	packssdw mm2, mm3
	packssdw mm4, mm5
	packssdw mm6, mm7
	movntq qword [rdx + 0], mm0
	movntq qword [rdx + 8], mm2
	movntq qword [rdx + 16], mm4
	movntq qword [rdx + 24], mm6
	add rax, 64
	add rdx, 32
	dec ecx
	jnz .again
.tail:
	test edi, edi
	jz .end
.clamp2:
	mov esi, [rax]
	sar esi, 8
	cmp esi, 32767
	jg .high2
	cmp esi, -32768
	jnl .done2
	mov esi, -32768
	jmp .done2
.high2:
	mov esi, 32767
.done2:
	mov [rdx], si
	add rax, 4
	add rdx, 2
	dec edi
	jnz .clamp2
.end:
	sfence
	emms
.exit:
	ret
