/*
===========================================================================
Copyright (C) 1999-2005 Id Software, Inc.
Copyright (C) Nocturne contributors

This file is part of Quake III Arena source code.

Quake III Arena source code is free software; you can redistribute it
and/or modify it under the terms of the GNU General Public License as
published by the Free Software Foundation; either version 2 of the License,
or (at your option) any later version.

Quake III Arena source code is distributed in the hope that it will be
useful, but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.

You should have received a copy of the GNU General Public License
along with Quake III Arena source code; if not, write to the Free Software
Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301  USA
===========================================================================
*/

// Nocturne の網：qcommon/net_ip.c が持つ関数を、net.NLIB の UDP と名前引きの上に置く。
// UDP の socket は一つで、両方の family（IPv4、IPv6）の全部の住所に立つ。受けは socket の見張り（N_SOCKET_RECEIVABLE）の
// 完了で待ち、名前引きの仕事の完了も同じ待ち行列へ来る。
// 住所が取る port は、netadr_t の約束どおり網の順（BigShort）で持ち、endpoint の port は機械の順。

#include "../qcommon/q_shared.h"
#include "../qcommon/qcommon.h"
#include "../client/client.h"

#include <nocturne/net.h>
#include "nocturne_local.h"

#define MAX_RESOLVED 16

// LAN の探しで NA_MULTICAST6 が指す群（IPv6、範囲は admin-local）。
#define MULTICAST6_GROUP "ff04::696f:7175:616b:6533"

// 待ち行列の完了の key
#define KEY_SOCKET 1
#define KEY_LOOKUP 2

static cvar_t *net_enabled;
static cvar_t *net_port;
static cvar_t *net_dropsim;

static n_handle netClass;		// 網の級（socket を開く権利）。0 は開いていない
static n_handle udpSocket;		// 0 は開いていない
static n_handle completions;	// 0 は作っていない
static qboolean networkingEnabled = qfalse;
static qboolean multicastJoined = qfalse;

static uint16_t PortToHost( uint16_t port )
{
	return (uint16_t)BigShort( (short)port );
}

static uint16_t PortToNet( uint16_t port )
{
	return (uint16_t)BigShort( (short)port );
}


static n_text Text( const char *s )
{
	return (n_text){ (const uint8_t *)s, strlen( s ) };
}


// 完了の待ち行列。一度作れば、プロセスの終わりまで使う。
static n_handle Completions( void )
{
	if ( !completions ) {
		// 輪は 1 ページ分（溢れた完了はカーネルの溢れの列で待つ）
		N_FRAME_OF( struct n_completion_queue_create ) params = {
			n_frame_head( N_COMPLETION_QUEUE_CREATE_SCHEMA, sizeof( struct n_completion_queue_create ), 0 ),
			{ n_memory_page_bytes() / sizeof( struct n_completion ), 0 } };
		const struct n_frames frames = { &params.head, sizeof( params ), NULL, 0 };

		if ( n_object_create( N_TEXT( N_TYPE_COMPLETION_QUEUE ), n_process_startup()->job, &frames, &completions ) < 0 )
			completions = 0;
	}
	return completions;
}


// NUL で終わる text が住所の文字なら *ip に読んで真。
static qboolean ParseIp( const char *text, struct n_net_ip *ip )
{
	return n_net_ip_parse( Text( text ), ip ) >= 0 ? qtrue : qfalse;
}


// ip の文字を text に NUL で終えて書く。書けなければ偽で、text は空。
static qboolean FormatIp( const struct n_net_ip *ip, char *text, size_t capacity )
{
	n_result n = n_net_ip_text( ip, (uint8_t *)text, capacity - 1 );

	if ( n < 0 || (size_t)n >= capacity ) {
		text[0] = '\0';
		return qfalse;
	}
	text[n] = '\0';
	return qtrue;
}


/*
===================
住所の変換
===================
*/
static void EndpointToNetadr( const struct n_net_endpoint *ep, netadr_t *a )
{
	Com_Memset( a, 0, sizeof( *a ) );

	if ( ep->ip.family == N_NET_IPV4 ) {
		a->type = NA_IP;
		Com_Memcpy( a->ipv._4, ep->ip.bytes, 4 );
	} else if ( ep->ip.family == N_NET_IPV6 ) {
		a->type = NA_IP6;
		Com_Memcpy( a->ipv._6, ep->ip.bytes, 16 );
		a->scope_id = (uint32_t)ep->ip.zone;
	} else {
		a->type = NA_BAD;
		return;
	}
	a->port = PortToNet( (uint16_t)ep->port );
}


static qboolean NetadrToEndpoint( const netadr_t *a, struct n_net_endpoint *ep )
{
	Com_Memset( ep, 0, sizeof( *ep ) );

	switch ( a->type ) {
	case NA_IP:
		ep->ip.family = N_NET_IPV4;
		Com_Memcpy( ep->ip.bytes, a->ipv._4, 4 );
		break;
	case NA_IP6:
		ep->ip.family = N_NET_IPV6;
		Com_Memcpy( ep->ip.bytes, a->ipv._6, 16 );
		ep->ip.zone = a->scope_id;
		break;
	case NA_MULTICAST6:
		if ( !ParseIp( MULTICAST6_GROUP, &ep->ip ) )
			return qfalse;
		break;
	default:
		return qfalse;
	}
	ep->port = PortToHost( a->port );
	return qtrue;
}


/*
===================
名前引き

name の住所を found へ max まで書き、数を返す（引けなければ負）。答えは family ごとに届き、最後の答えで終わる。
===================
*/
static int Lookup( const char *name, uint64_t families, struct n_net_ip *found, int max )
{
	struct n_net_task *task;
	n_handle cq = Completions();
	int count = 0;
	qboolean last = qfalse, ok = qfalse;

	if ( !cq || n_net_lookup( 0, Text( name ), families, NULL, cq, KEY_LOOKUP, &task ) < 0 )
		return -1;

	while ( !last ) {
		struct n_net_answer *answer;
		n_result r = n_net_lookup_take( task, &answer );

		if ( r == -N_ERR_NOT_READY ) {
			struct n_completion completion;
			if ( n_cq_wait( cq, &completion, 1, 1, N_CLOCK_NEVER ) < 0 )
				break;
			continue;
		}
		if ( r < 0 )
			break;

		if ( answer->status == N_NET_LOOKUP_OK ) {
			uint64_t i;
			ok = qtrue;
			for ( i = 0; i < answer->count && count < max; i++ )
				found[ count++ ] = answer->addresses[i];
		}
		last = answer->last ? qtrue : qfalse;
		n_free( answer );
	}

	n_net_task_end( task );
	return ok ? count : -1;
}


/*
=============
Sys_StringToAdr

port の番号は読まず、住所だけを読む。
=============
*/
qboolean Sys_StringToAdr( const char *s, netadr_t *a, netadrtype_t family )
{
	struct n_net_ip found[MAX_RESOLVED];
	struct n_net_endpoint ep;
	uint64_t families = 0;
	int i, pick, count;

	if ( family == NA_IP )
		families = N_NET_LOOKUP_IPV4;
	else if ( family == NA_IP6 )
		families = N_NET_LOOKUP_IPV6;
	else {
		if ( !( net_enabled->integer & NET_ENABLEV4 ) )
			families = N_NET_LOOKUP_IPV6;
		else if ( !( net_enabled->integer & NET_ENABLEV6 ) )
			families = N_NET_LOOKUP_IPV4;
	}

	Com_Memset( &ep, 0, sizeof( ep ) );
	if ( ParseIp( s, &found[0] ) ) {
		count = 1;
	} else {
		count = Lookup( s, families, found, MAX_RESOLVED );
		if ( count < 0 ) {
			Com_Printf( "%s: %s の名前を引けない\n", __func__, s );
			return qfalse;
		}
	}

	// net_enabled が IPv6 を先にする（bit 4）のでなければ IPv4 を選ぶ
	pick = -1;
	for ( i = 0; i < count; i++ ) {
		qboolean v6 = found[i].family == N_NET_IPV6;
		if ( v6 && !( net_enabled->integer & NET_ENABLEV6 ) )
			continue;
		if ( !v6 && !( net_enabled->integer & NET_ENABLEV4 ) )
			continue;
		if ( pick < 0 || ( ( net_enabled->integer & 4 ) != 0 ) == v6 ) {
			pick = i;
			if ( ( ( net_enabled->integer & 4 ) != 0 ) == v6 )
				break;
		}
	}

	if ( pick < 0 ) {
		Com_Printf( "%s: %s の名前を引けない：求める種類の住所が無い\n", __func__, s );
		return qfalse;
	}

	ep.ip = found[pick];
	ep.port = 0;
	EndpointToNetadr( &ep, a );
	return qtrue;
}


/*
===================
NET_CompareBaseAdrMask

port を除き、netmask の bit の数まで比べる。
===================
*/
qboolean NET_CompareBaseAdrMask( const netadr_t *a, const netadr_t *b, unsigned int netmask )
{
	byte cmpmask, *addra, *addrb;
	int curbyte;

	if ( a->type != b->type )
		return qfalse;

	if ( a->type == NA_LOOPBACK )
		return qtrue;

	if ( a->type == NA_IP ) {
		addra = (byte *) &a->ipv._4;
		addrb = (byte *) &b->ipv._4;

		if ( netmask > 32 )
			netmask = 32;
	}
	else if ( a->type == NA_IP6 ) {
		addra = (byte *) &a->ipv._6;
		addrb = (byte *) &b->ipv._6;

		if ( netmask > 128 )
			netmask = 128;
	}
	else {
		Com_Printf( "%s: 住所の種類が正しくない\n", __func__ );
		return qfalse;
	}

	curbyte = netmask >> 3;

	if ( curbyte && memcmp( addra, addrb, curbyte ) )
		return qfalse;

	netmask &= 0x07;
	if ( netmask ) {
		cmpmask = (1 << netmask) - 1;
		cmpmask <<= 8 - netmask;

		if ( ( addra[curbyte] & cmpmask ) == ( addrb[curbyte] & cmpmask ) )
			return qtrue;
	}
	else
		return qtrue;

	return qfalse;
}


qboolean NET_CompareBaseAdr( const netadr_t *a, const netadr_t *b )
{
	return NET_CompareBaseAdrMask( a, b, ~0U );
}


const char *NET_AdrToString( const netadr_t *a )
{
	static char s[NET_ADDRSTRMAXLEN];
	struct n_net_endpoint ep;

	if ( a->type == NA_LOOPBACK )
		strcpy( s, "loopback" );
	else if ( a->type == NA_BOT )
		strcpy( s, "bot" );
	else if ( NetadrToEndpoint( a, &ep ) ) {
		FormatIp( &ep.ip, s, sizeof( s ) );
	}
	else
		s[0] = '\0';

	return s;
}


const char *NET_AdrToStringwPort( const netadr_t *a )
{
	static char s[NET_ADDRSTRMAXLEN + 8]; // strlen("[]:65535") を含む

	if ( a->type == NA_LOOPBACK )
		strcpy( s, "loopback" );
	else if ( a->type == NA_BOT )
		strcpy( s, "bot" );
	else if ( a->type == NA_IP )
		Com_sprintf( s, sizeof( s ), "%s:%hu", NET_AdrToString( a ), PortToHost( a->port ) );
	else if ( a->type == NA_IP6 )
		Com_sprintf( s, sizeof( s ), "[%s]:%hu", NET_AdrToString( a ), PortToHost( a->port ) );
	else
		s[0] = '\0';

	return s;
}


qboolean NET_CompareAdr( const netadr_t *a, const netadr_t *b )
{
	if ( !NET_CompareBaseAdr( a, b ) )
		return qfalse;

	if ( a->type == NA_IP || a->type == NA_IP6 ) {
		if ( a->port == b->port )
			return qtrue;
	}
	else
		return qtrue;

	return qfalse;
}


qboolean NET_IsLocalAddress( const netadr_t *adr )
{
	return adr->type == NA_LOOPBACK;
}


/*
===================
この機械の住所

網の級の問い "addresses" の答え（n_free で返す）と、その住所の数。網の級が無ければ NULL と 0。
===================
*/
static struct n_frame *LocalAddresses( const struct n_net_address **list, int *count )
{
	struct n_frame *answer;

	*list = NULL;
	*count = 0;
	if ( !netClass || Nocturne_Query( netClass, N_TEXT( N_NET_QUERY_ADDRESSES ), N_NET_ADDRESSES_SCHEMA, 0, &answer ) < 0 )
		return NULL;
	*list = n_frame_payload( answer );
	*count = (int)( answer->payload_bytes / sizeof( struct n_net_address ) );
	return answer;
}


static qboolean SamePrefix( const struct n_net_ip *a, const struct n_net_ip *b, uint64_t bits )
{
	uint64_t whole = bits >> 3;
	uint64_t rest = bits & 7;

	if ( a->family != b->family || whole > sizeof( a->bytes ) )
		return qfalse;
	if ( memcmp( a->bytes, b->bytes, whole ) != 0 )
		return qfalse;
	if ( rest ) {
		byte mask = (byte)( 0xff << ( 8 - rest ) );
		if ( ( a->bytes[whole] & mask ) != ( b->bytes[whole] & mask ) )
			return qfalse;
	}
	return qtrue;
}


/*
==================
Sys_IsLANAddress

LAN のクライアントには rate の変数を使わない。
==================
*/
qboolean Sys_IsLANAddress( const netadr_t *adr )
{
	const struct n_net_address *local;
	struct n_net_endpoint ep;
	struct n_frame *answer;
	qboolean lan = qfalse;
	int i, count;

	if ( adr->type == NA_LOOPBACK )
		return qtrue;

	if ( adr->type == NA_IP ) {
		// RFC 1918 の網と loopback の網
		if ( adr->ipv._4[0] == 10 )
			return qtrue;
		if ( adr->ipv._4[0] == 172 && ( adr->ipv._4[1] & 0xf0 ) == 16 )
			return qtrue;
		if ( adr->ipv._4[0] == 192 && adr->ipv._4[1] == 168 )
			return qtrue;
		if ( adr->ipv._4[0] == 127 )
			return qtrue;
	}
	else if ( adr->type == NA_IP6 ) {
		if ( adr->ipv._6[0] == 0xfe && ( adr->ipv._6[1] & 0xc0 ) == 0x80 )
			return qtrue;
		if ( ( adr->ipv._6[0] & 0xfe ) == 0xfc )
			return qtrue;
	}

	if ( !NetadrToEndpoint( adr, &ep ) )
		return qfalse;

	answer = LocalAddresses( &local, &count );
	for ( i = 0; i < count && !lan; i++ ) {
		if ( SamePrefix( &local[i].ip, &ep.ip, local[i].prefix ) )
			lan = qtrue;
	}
	n_free( answer );

	return lan;
}


/*
==================
Sys_ShowIP
==================
*/
void Sys_ShowIP( void )
{
	const struct n_net_address *local;
	struct n_frame *answer;
	char text[NET_ADDRSTRMAXLEN];
	int i, count;

	answer = LocalAddresses( &local, &count );
	for ( i = 0; i < count; i++ ) {
		if ( !FormatIp( &local[i].ip, text, sizeof( text ) ) )
			continue;
		if ( local[i].ip.family == N_NET_IPV4 )
			Com_Printf( "IP: %s\n", text );
		else
			Com_Printf( "IP6: %s\n", text );
	}
	n_free( answer );
}


/*
==================
Sys_SendPacket
==================
*/
static void SendTo( const struct n_net_endpoint *to, int length, const void *data, qboolean quiet )
{
	const struct n_net_send send = { *to, data, (uint64_t)length };
	const struct n_net_send_list list = { &send, 1 };
	n_result r = n_handle_call( udpSocket, N_UDP_SEND, (void *)&list, sizeof( list ) );

	// 送りの量が上限ならパケットを捨てる
	if ( r < 0 && r != -N_ERR_NOT_READY && !quiet )
		Com_Printf( "Sys_SendPacket: 誤り %i\n", (int)-r );
}


// 網の全体への broadcast はネットワークの構成の権利が要るので、プログラムは網ごとの directed broadcast へ送る。
static void SendBroadcast( const struct n_net_endpoint *to, int length, const void *data )
{
	const struct n_net_address *local;
	struct n_frame *answer;
	int i, count;

	answer = LocalAddresses( &local, &count );
	for ( i = 0; i < count; i++ ) {
		struct n_net_endpoint target = *to;
		uint64_t bits = local[i].prefix;
		int byteIndex;

		if ( local[i].ip.family != N_NET_IPV4 || local[i].state != N_NET_PREFERRED || bits >= 32 )
			continue;

		target.ip = local[i].ip;
		for ( byteIndex = 0; byteIndex < 4; byteIndex++ ) {
			int64_t hostBits = 8 * ( byteIndex + 1 ) - (int64_t)bits;
			if ( hostBits <= 0 )
				continue;
			target.ip.bytes[byteIndex] |= hostBits >= 8 ? 0xff : (byte)( 0xff >> ( 8 - hostBits ) );
		}
		SendTo( &target, length, data, qtrue );
	}
	n_free( answer );
}


void Sys_SendPacket( int length, const void *data, const netadr_t *to )
{
	struct n_net_endpoint ep;

	switch ( to->type ) {
	case NA_BROADCAST:
	case NA_IP:
	case NA_IP6:
	case NA_MULTICAST6:
		break;
	default:
		Com_Error( ERR_FATAL, "Sys_SendPacket: 住所の種類が正しくない %i", to->type );
		return;
	}

	if ( !udpSocket )
		return;

	if ( to->type == NA_MULTICAST6 && ( net_enabled->integer & NET_DISABLEMCAST ) )
		return;

	if ( to->type == NA_BROADCAST ) {
		Com_Memset( &ep, 0, sizeof( ep ) );
		ep.ip.family = N_NET_IPV4;
		ep.port = PortToHost( to->port );
		SendBroadcast( &ep, length, data );
		return;
	}

	if ( !NetadrToEndpoint( to, &ep ) )
		return;

	SendTo( &ep, length, data, qfalse );
}


/*
==================
NET_Event

socket に着いて待っている datagram を全部渡す。一つでも渡せば真。
==================
*/
static qboolean NET_Event( void )
{
	byte bufData[ MAX_MSGLEN_BUF ];
	qboolean delivered = qfalse;
	netadr_t from;
	msg_t netmsg;

	while ( udpSocket ) {
		struct n_net_received got = { .data = bufData, .capacity = MAX_MSGLEN };
		struct n_net_receive_list list = { &got, 1 };

		if ( n_handle_call( udpSocket, N_UDP_RECEIVE, &list, sizeof( list ) ) != 1 )
			break;

		// 送った datagram への誤りの知らせ。socket はそのまま使える
		if ( got.reason )
			continue;

		EndpointToNetadr( &got.from, &from );
		if ( from.type == NA_BAD )
			continue;

		if ( got.bytes >= MAX_MSGLEN ) {
			Com_Printf( "%s から大きすぎるパケット\n", NET_AdrToString( &from ) );
			continue;
		}

		MSG_Init( &netmsg, bufData, MAX_MSGLEN );
		netmsg.cursize = (int)got.bytes;
		netmsg.readcount = 0;

		if ( net_dropsim->value > 0.0f && net_dropsim->value <= 100.0f ) {
			// 着いたパケットの net_dropsim パーセントを捨てる
			if ( rand() < (int) ( ( (double) RAND_MAX ) / 100.0 * (double) net_dropsim->value ) )
				continue;
		}

		delivered = qtrue;
		if ( com_sv_running->integer || com_dedicated->integer )
			Com_RunAndTimeServerPacket( &from, &netmsg );
		else
			CL_PacketEvent( &from, &netmsg );
	}

	return delivered;
}


/*
====================
NET_Sleep

timeout マイクロ秒か、網に何かが着くまで止まる。

網に着けば qfalse、ほかは qtrue を返す。
====================
*/
qboolean NET_Sleep( int timeout )
{
	struct n_completion completion[16];
	uint64_t deadline;

	if ( timeout < 0 )
		timeout = 0;

	deadline = n_clock_after( (uint64_t)timeout * N_NS_PER_US );

	if ( !udpSocket ) {
		n_sleep_until( deadline );
		return qtrue;
	}

	// 見張りは、着いた時に完了を置く：先に着いている物を渡してから待つ
	if ( NET_Event() )
		return qfalse;

	if ( n_cq_wait( completions, completion, ARRAY_LEN( completion ), 1, deadline ) > 0 && NET_Event() )
		return qfalse;

	return qtrue;
}


/*
====================
IPv6 multicast

LAN のサーバーの探しは MULTICAST6_GROUP へ送り、サーバーは link-local の住所を持つ全部の adapter でその群に入る。
====================
*/
static void MulticastMembership( qboolean enter )
{
	const struct n_net_address *local;
	struct n_frame *answer;
	struct n_net_join join;
	int i, count;

	Com_Memset( &join, 0, sizeof( join ) );
	if ( !ParseIp( MULTICAST6_GROUP, &join.group ) )
		return;
	join.join = enter ? 1 : 0;

	answer = LocalAddresses( &local, &count );
	for ( i = 0; i < count; i++ ) {
		if ( local[i].ip.family == N_NET_IPV6 && ( n_net_ip_class( &local[i].ip ) & N_NET_IP_LINK_LOCAL ) ) {
			join.adapter = local[i].adapter;
			n_handle_call( udpSocket, N_UDP_JOIN, &join, sizeof( join ) );
		}
	}
	n_free( answer );
}


void NET_JoinMulticast6( void )
{
	if ( !udpSocket || multicastJoined || ( net_enabled->integer & NET_DISABLEMCAST ) )
		return;

	MulticastMembership( qtrue );
	multicastJoined = qtrue;
}


void NET_LeaveMulticast6( void )
{
	if ( !udpSocket || !multicastJoined )
		return;

	MulticastMembership( qfalse );
	multicastJoined = qfalse;
}


/*
====================
NET_OpenSocket

空いた port を探すので、幾つものサーバーをそれぞれ別の net_port なしで起動できる。
====================
*/
static void NET_OpenSocket( void )
{
	int i, port = net_port->integer;
	int families = net_enabled->integer & ( NET_ENABLEV4 | NET_ENABLEV6 );

	if ( !families )
		return;

	if ( !netClass && n_net_open( 0, &netClass ) < 0 ) {
		netClass = 0;
		Com_Printf( "警告：網を使えない\n" );
		return;
	}
	if ( !Completions() ) {
		Com_Printf( "警告：完了の待ち行列を作れない\n" );
		return;
	}

	for ( i = 0; i < 10; i++ ) {
		struct n_net_udp_open open;
		n_result r;

		Com_Memset( &open, 0, sizeof( open ) );
		open.local.ip.family = families == NET_ENABLEV4 ? N_NET_IPV4 : families == NET_ENABLEV6 ? N_NET_IPV6 : N_NET_ANY;
		open.local.port = (uint64_t)( port + i );

		r = n_handle_call( netClass, N_NET_UDP_OPEN, &open, sizeof( open ) );
		if ( r < 0 )
			continue;
		udpSocket = (n_handle)r;
		if ( n_handle_watch( udpSocket, N_SOCKET_RECEIVABLE, completions, KEY_SOCKET ) < 0 ) {
			n_handle_close( udpSocket );
			udpSocket = 0;
			break;
		}
		Cvar_SetIntegerValue( "net_port", port + i );
		return;
	}

	Com_Printf( "警告：UDP の socket を開けない\n" );
}


static void NET_CloseSocket( void )
{
	if ( udpSocket ) {
		multicastJoined = qfalse;
		n_handle_close( udpSocket );
		udpSocket = 0;
	}
}


static qboolean NET_GetCvars( void )
{
	int modified;

	// サーバーの IPv6 は所有者が入れる。クライアントは IPv6 だけのホストに届くよう入れておく。
	net_enabled = Cvar_Get( "net_enabled", com_dedicated && com_dedicated->integer ? "1" : "3",
		CVAR_LATCH | CVAR_ARCHIVE_ND | CVAR_NORESTART );
	Cvar_SetDescription( net_enabled, "ネットワークの設定（bit の組）：\n"
		" 1 - IPv4 を使う\n"
		" 2 - IPv6 を使う\n"
		" 4 - IPv4 より IPv6 の接続を先にする\n"
		" 8 - IPv6 の multicast を使わない" );
	Cvar_CheckRange( net_enabled, NULL, NULL, CV_INTEGER );
	modified = net_enabled->modified;
	net_enabled->modified = qfalse;

	net_port = Cvar_Get( "net_port", va( "%i", PORT_SERVER ), CVAR_LATCH | CVAR_NORESTART );
	Cvar_CheckRange( net_port, "0", "65535", CV_INTEGER );
	Cvar_SetDescription( net_port, "使うネットワークの port。" );
	modified += net_port->modified;
	net_port->modified = qfalse;

	net_dropsim = Cvar_Get( "net_dropsim", "", CVAR_TEMP );
	Cvar_SetDescription( net_dropsim, "試験のためにパケットを捨てる割合。" );

	return modified ? qtrue : qfalse;
}


static void NET_Config( qboolean enableNetworking )
{
	qboolean modified;

	NET_FlushPacketQueue( -99999 );

	// 保留した cvar の変更を読む
	modified = NET_GetCvars();

	if ( !net_enabled->integer )
		enableNetworking = qfalse;

	// 有効かどうかが同じで cvar も変わっていなければ、何もしない
	if ( enableNetworking == networkingEnabled && !modified )
		return;

	NET_CloseSocket();
	networkingEnabled = enableNetworking;

	if ( enableNetworking )
		NET_OpenSocket();
}


static void NET_Restart_f( void )
{
	NET_Config( qtrue );
}


void NET_Init( void )
{
	NET_Config( qtrue );

	Cmd_AddCommand( "net_restart", NET_Restart_f );
}


void NET_Shutdown( void )
{
	if ( !networkingEnabled )
		return;

	NET_Config( qfalse );
}
