; Nocturne の関数の呼び方（docs/nocturne-native-abi.md の §0）で書いた S_WriteLinearBlastStereo16_SSE_x64（AVX-512F）。
; void S_WriteLinearBlastStereo16_SSE_x64( int *src, short *dst, int count )
; 引数は src が rax、dst が rdx、count が edi。count 個の int32 を 8 bit 右へ算術シフトし、符号付きの飽和で int16 にして
; dst に書く。16 個ずつ vpsrad と vpmovsdw で処理し、16 個に満たない残りはマスクレジスター k1 で一度に処理する
; （マスクで外した要素はメモリを読まず、書かないので、src と dst の範囲の外に触れない）。src と dst の整列は要らない。
; 書き込みは非一時の形を使わない：narrowing の書き込みに非一時の形が無く、書き込み先は直後に読まれる小さな音のバッファーである。
; rcx と rsi は呼び出しで壊れる値なので保存しない。zmm の上位を使うので、出口で vzeroupper を実行する。
bits 64
default rel
section .text

global S_WriteLinearBlastStereo16_SSE_x64:function
S_WriteLinearBlastStereo16_SSE_x64:
	test edi, edi
	jle .exit
.block:
	cmp edi, 16
	jb .tail
	vpsrad zmm0, zword [rax], 8
	vpmovsdw yword [rdx], zmm0
	add rax, 64
	add rdx, 32
	sub edi, 16
	jnz .block
	jmp .done
.tail:
	mov ecx, edi
	mov esi, 1
	shl esi, cl
	dec esi
	kmovw k1, esi
	vpsrad zmm0{k1}{z}, zword [rax], 8
	vpmovsdw yword [rdx]{k1}, zmm0
.done:
	vzeroupper
.exit:
	ret
