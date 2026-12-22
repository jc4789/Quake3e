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

// Nocturne の網：qcommon/net_ip.c の代わり。
// IPv4 と IPv6 の UDP の socket を一つずつ持つ。着いた知らせは、プロセスに一つの完了の待ち行列（nocturne_main.c）へ来る。
// netadr_t の port は網の順、struct n_net_endpoint の port は機械の順。

#include "../qcommon/q_shared.h"
#include "../qcommon/qcommon.h"
#include "../client/client.h"

#include <nocturne/net.h>
#include "nocturne_local.h"

#define MAX_RESOLVED 16

// 一回の呼び出しで受ける datagram の数
#define RECEIVE_BATCH 16

// LAN の探しで NA_MULTICAST6 が指す群
#define NET_MULTICAST_IP6 "ff04::696f:7175:616b:6533"

// SOCKS の server の答えを待つ長さ
#define SOCKS_WAIT_NS ( 10 * N_NS_PER_S )
// SOCKS の UDP の datagram の頭：予約 2、断片の番号、住所の種類、IPv4 の住所、port
#define SOCKS_UDP_HEADER 10
#define SOCKS_UDP_PAYLOAD 2000

static cvar_t	*net_enabled;

static cvar_t	*net_socksEnabled;
static cvar_t	*net_socksServer;
static cvar_t	*net_socksPort;
static cvar_t	*net_socksUsername;
static cvar_t	*net_socksPassword;

static cvar_t	*net_ip;
static cvar_t	*net_port;
static cvar_t	*net_ip6;
static cvar_t	*net_port6;
static cvar_t	*net_mcast6addr;
static cvar_t	*net_mcast6iface;
static cvar_t	*net_dropsim;

typedef enum {
	UDP_IP,
	UDP_IP6,
	UDP_MULTICAST6,		// IPv6 の socket が一つの住所だけに立つ時の、群の受け手
	UDP_COUNT
} udpIndex_t;

static n_handle	netClass;					// socket を開く権利。0 は開いていない
static n_handle	udpSockets[ UDP_COUNT ];	// 0 は開いていない
static qboolean	networkingEnabled;

static struct n_net_ip	multicastGroup;
static udpIndex_t		multicastMember = UDP_COUNT;	// 群に入っている socket

static n_handle					socksConnection;	// 開いている間、中継が続く
static struct n_net_endpoint	socksRelay;
static qboolean					usingSocks;


static n_text Text( const char *s )
{
	return (n_text){ (const uint8_t *)s, strlen( s ) };
}


static uint16_t SwapPort( uint16_t port )
{
	return (uint16_t)BigShort( (short)port );
}


static qboolean ParseIp( const char *text, struct n_net_ip *ip )
{
	return n_net_ip_parse( Text( text ), ip ) >= 0;
}


static const char *FormatIp( const struct n_net_ip *ip, char *text, size_t capacity )
{
	const n_result length = n_net_ip_text( ip, (uint8_t *)text, capacity - 1 );

	text[ length < 0 || (size_t)length >= capacity ? 0 : (size_t)length ] = '\0';
	return text;
}


static qboolean SameEndpoint( const struct n_net_endpoint *a, const struct n_net_endpoint *b )
{
	return a->port == b->port && a->ip.family == b->ip.family && !memcmp( a->ip.bytes, b->ip.bytes, sizeof( a->ip.bytes ) );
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
		Com_Memcpy( a->ipv._4, ep->ip.bytes, sizeof( a->ipv._4 ) );
	} else if ( ep->ip.family == N_NET_IPV6 ) {
		a->type = NA_IP6;
		Com_Memcpy( a->ipv._6, ep->ip.bytes, sizeof( a->ipv._6 ) );
		a->scope_id = (uint32_t)ep->ip.zone;
	} else {
		a->type = NA_BAD;
		return;
	}
	a->port = SwapPort( (uint16_t)ep->port );
}


static qboolean NetadrToEndpoint( const netadr_t *a, struct n_net_endpoint *ep )
{
	Com_Memset( ep, 0, sizeof( *ep ) );

	switch ( a->type ) {
	case NA_IP:
		ep->ip.family = N_NET_IPV4;
		Com_Memcpy( ep->ip.bytes, a->ipv._4, sizeof( a->ipv._4 ) );
		break;
	case NA_IP6:
		ep->ip.family = N_NET_IPV6;
		Com_Memcpy( ep->ip.bytes, a->ipv._6, sizeof( a->ipv._6 ) );
		ep->ip.zone = a->scope_id;
		break;
	case NA_MULTICAST6:
		ep->ip = multicastGroup;
		break;
	default:
		return qfalse;
	}
	ep->port = SwapPort( a->port );
	return qtrue;
}


/*
===================
名前引き

name の住所を found へ max まで書き、数を返す（引けなければ負）。答えは family ごとに届く。
===================
*/
static int Lookup( const char *name, uint64_t families, struct n_net_ip *found, int max )
{
	const n_handle completions = Nocturne_Completions();
	struct n_net_task *task;
	int count = 0;
	qboolean last = qfalse, ok = qfalse;

	if ( !completions || n_net_lookup( 0, Text( name ), families, NULL, completions, COMPLETION_LOOKUP, &task ) < 0 )
		return -1;

	while ( !last ) {
		struct n_net_answer *answer;
		const n_result r = n_net_lookup_take( task, &answer );
		uint64_t i;

		if ( r == -N_ERR_NOT_READY ) {
			while ( !Nocturne_Happened( COMPLETION_LOOKUP ) )
				Nocturne_Wait( N_CLOCK_NEVER );
			continue;
		}
		if ( r < 0 )
			break;

		if ( answer->status == N_NET_LOOKUP_OK ) {
			ok = qtrue;
			for ( i = 0; i < answer->count && count < max; i++ )
				found[ count++ ] = answer->addresses[i];
		}
		last = answer->last != 0;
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
	const qboolean preferV6 = ( net_enabled->integer & NET_PRIOV6 ) != 0;
	struct n_net_ip found[ MAX_RESOLVED ];
	struct n_net_endpoint ep;
	uint64_t families = 0;
	int i, count, pick = -1;

	if ( family == NA_IP || !( net_enabled->integer & NET_ENABLEV6 ) )
		families = N_NET_LOOKUP_IPV4;
	else if ( family == NA_IP6 || !( net_enabled->integer & NET_ENABLEV4 ) )
		families = N_NET_LOOKUP_IPV6;

	if ( ParseIp( s, &found[0] ) ) {
		count = 1;
	} else {
		count = Lookup( s, families, found, ARRAY_LEN( found ) );
		if ( count < 0 ) {
			Com_Printf( "Sys_StringToAdr: can't resolve %s\n", s );
			return qfalse;
		}
	}

	for ( i = 0; i < count; i++ ) {
		const qboolean v6 = found[i].family == N_NET_IPV6;

		if ( families && families != ( v6 ? N_NET_LOOKUP_IPV6 : N_NET_LOOKUP_IPV4 ) )
			continue;
		if ( pick < 0 )
			pick = i;
		if ( v6 == preferV6 ) {
			pick = i;
			break;
		}
	}

	if ( pick < 0 ) {
		Com_Printf( "Sys_StringToAdr: %s has no address of the required type\n", s );
		return qfalse;
	}

	ep.ip = found[ pick ];
	ep.port = 0;
	EndpointToNetadr( &ep, a );
	return qtrue;
}


/*
===================
NET_CompareBaseAdrMask

Compare without port, and up to the bit number given in netmask.
===================
*/
qboolean NET_CompareBaseAdrMask( const netadr_t *a, const netadr_t *b, unsigned int netmask )
{
	const byte *addra, *addrb;
	unsigned int bytes, bits;

	if ( a->type != b->type )
		return qfalse;

	switch ( a->type ) {
	case NA_LOOPBACK:
		return qtrue;
	case NA_IP:
		addra = a->ipv._4;
		addrb = b->ipv._4;
		netmask = MIN( netmask, 8 * sizeof( a->ipv._4 ) );
		break;
	case NA_IP6:
		addra = a->ipv._6;
		addrb = b->ipv._6;
		netmask = MIN( netmask, 8 * sizeof( a->ipv._6 ) );
		break;
	default:
		Com_Printf( "%s: bad address type\n", __func__ );
		return qfalse;
	}

	bytes = netmask / 8;
	bits = netmask % 8;

	if ( memcmp( addra, addrb, bytes ) )
		return qfalse;

	return !bits || !( ( addra[ bytes ] ^ addrb[ bytes ] ) >> ( 8 - bits ) );
}


/*
===================
NET_CompareBaseAdr

Compares without the port
===================
*/
qboolean NET_CompareBaseAdr( const netadr_t *a, const netadr_t *b )
{
	return NET_CompareBaseAdrMask( a, b, ~0U );
}


const char *NET_AdrToString( const netadr_t *a )
{
	static char s[ NET_ADDRSTRMAXLEN ];
	struct n_net_endpoint ep;

	if ( a->type == NA_LOOPBACK )
		return "loopback";
	if ( a->type == NA_BOT )
		return "bot";
	if ( ( a->type == NA_IP || a->type == NA_IP6 ) && NetadrToEndpoint( a, &ep ) )
		return FormatIp( &ep.ip, s, sizeof( s ) );

	return "";
}


const char *NET_AdrToStringwPort( const netadr_t *a )
{
	static char s[ NET_ADDRSTRMAXLEN + 8 ]; // + strlen( "[]:65535" )

	if ( a->type != NA_IP && a->type != NA_IP6 )
		return NET_AdrToString( a );

	Com_sprintf( s, sizeof( s ), a->type == NA_IP6 ? "[%s]:%hu" : "%s:%hu", NET_AdrToString( a ), SwapPort( a->port ) );
	return s;
}


qboolean NET_CompareAdr( const netadr_t *a, const netadr_t *b )
{
	if ( !NET_CompareBaseAdr( a, b ) )
		return qfalse;

	return ( a->type != NA_IP && a->type != NA_IP6 ) || a->port == b->port;
}


qboolean NET_IsLocalAddress( const netadr_t *adr )
{
	return adr->type == NA_LOOPBACK;
}


/*
===================
この機械の住所

住所の並びの塊（n_free で返す）を返し、並びを *list へ、数を *count へ置く。
===================
*/
static struct n_frame *LocalAddresses( const struct n_net_address **list, uint64_t *count )
{
	struct n_frame *answer;
	uint64_t bytes;

	*list = NULL;
	*count = 0;

	if ( !netClass || n_handle_query_all( netClass, N_TEXT( N_NET_QUERY_ADDRESSES ), &answer, &bytes ) < 0 )
		return NULL;

	if ( n_frame_is( answer, N_NET_ADDRESSES_SCHEMA ) ) {
		*list = n_frame_payload( answer );
		*count = answer->payload_bytes / sizeof( **list );
	}
	return answer;
}


/*
==================
Sys_IsLANAddress

LAN clients will have their rate var ignored
==================
*/
qboolean Sys_IsLANAddress( const netadr_t *adr )
{
	const struct n_net_address *local;
	struct n_frame *answer;
	qboolean lan = qfalse;
	uint64_t i, count;

	if ( adr->type == NA_LOOPBACK )
		return qtrue;

	if ( adr->type == NA_IP ) {
		// private networks and the loopback network
		if ( adr->ipv._4[0] == 10 || adr->ipv._4[0] == 127 )
			return qtrue;
		if ( adr->ipv._4[0] == 172 && ( adr->ipv._4[1] & 0xf0 ) == 16 )
			return qtrue;
		if ( adr->ipv._4[0] == 192 && adr->ipv._4[1] == 168 )
			return qtrue;
	} else if ( adr->type == NA_IP6 ) {
		// link-local and unique local addresses
		if ( adr->ipv._6[0] == 0xfe && ( adr->ipv._6[1] & 0xc0 ) == 0x80 )
			return qtrue;
		if ( ( adr->ipv._6[0] & 0xfe ) == 0xfc )
			return qtrue;
	} else {
		return qfalse;
	}

	// now compare against the networks this computer is member of
	answer = LocalAddresses( &local, &count );
	for ( i = 0; i < count && !lan; i++ ) {
		const struct n_net_endpoint ep = { .ip = local[i].ip };
		netadr_t a;

		EndpointToNetadr( &ep, &a );
		lan = a.type == adr->type && NET_CompareBaseAdrMask( &a, adr, local[i].prefix );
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
	char text[ NET_ADDRSTRMAXLEN ];
	uint64_t i, count;

	answer = LocalAddresses( &local, &count );
	for ( i = 0; i < count; i++ )
		Com_Printf( local[i].ip.family == N_NET_IPV4 ? "IP: %s\n" : "IP6: %s\n", FormatIp( &local[i].ip, text, sizeof( text ) ) );
	n_free( answer );
}


/*
==================
送り
==================
*/
static void SendTo( udpIndex_t index, const struct n_net_endpoint *to, const void *data, int length, qboolean quiet )
{
	const struct n_net_send send = { .to = *to, .data = data, .bytes = (uint64_t)length };
	struct n_net_send_list list = { &send, 1 };
	n_result r;

	if ( !udpSockets[ index ] )
		return;

	r = n_handle_call( udpSockets[ index ], N_UDP_SEND, &list, sizeof( list ) );

	// 送りの量が上限ならパケットを捨てる
	if ( r < 0 && r != -N_ERR_NOT_READY && !quiet )
		Com_Printf( "Sys_SendPacket: result %i\n", (int)r );
}


// 網の全体への broadcast には網の構成の権利が要るので、つながっている網ごとの broadcast の住所へ送る。
static void SendBroadcast( uint64_t port, const void *data, int length )
{
	const struct n_net_address *local;
	struct n_frame *answer;
	uint64_t i, bit, count;

	answer = LocalAddresses( &local, &count );
	for ( i = 0; i < count; i++ ) {
		struct n_net_endpoint to = { .ip = local[i].ip, .port = port };

		if ( to.ip.family != N_NET_IPV4 || local[i].state != N_NET_PREFERRED || local[i].prefix > 30 )
			continue;

		for ( bit = local[i].prefix; bit < 32; bit++ )
			to.ip.bytes[ bit / 8 ] |= 0x80 >> ( bit % 8 );
		SendTo( UDP_IP, &to, data, length, qtrue );
	}
	n_free( answer );
}


static void SendThroughSocks( const struct n_net_endpoint *to, const void *data, int length )
{
	byte packet[ SOCKS_UDP_HEADER + SOCKS_UDP_PAYLOAD ];

	if ( length > SOCKS_UDP_PAYLOAD )
		return;

	packet[0] = packet[1] = 0;
	packet[2] = 0;	// not fragmented
	packet[3] = 1;	// address type: IPv4
	Com_Memcpy( packet + 4, to->ip.bytes, 4 );
	packet[8] = (byte)( to->port >> 8 );
	packet[9] = (byte)to->port;
	Com_Memcpy( packet + SOCKS_UDP_HEADER, data, length );

	SendTo( UDP_IP, &socksRelay, packet, SOCKS_UDP_HEADER + length, qfalse );
}


/*
==================
Sys_SendPacket
==================
*/
void Sys_SendPacket( int length, const void *data, const netadr_t *to )
{
	struct n_net_endpoint ep;

	switch ( to->type ) {
	case NA_BROADCAST:
		SendBroadcast( SwapPort( to->port ), data, length );
		return;

	case NA_IP:
		NetadrToEndpoint( to, &ep );
		if ( usingSocks )
			SendThroughSocks( &ep, data, length );
		else
			SendTo( UDP_IP, &ep, data, length, qfalse );
		return;

	case NA_MULTICAST6:
		if ( net_enabled->integer & NET_DISABLEMCAST )
			return;
		// fall through
	case NA_IP6:
		NetadrToEndpoint( to, &ep );
		SendTo( UDP_IP6, &ep, data, length, qfalse );
		return;

	default:
		Com_Error( ERR_FATAL, "Sys_SendPacket: bad address type %i", to->type );
	}
}


/*
==================
NET_Event

着いて待っている datagram を全部渡す。一つでも渡せば真。
==================
*/
static qboolean DeliverPacket( const struct n_net_received *got, byte *data )
{
	netadr_t from;
	msg_t netmsg;

	// 送った datagram への誤りの知らせ。socket はそのまま使える
	if ( got->reason )
		return qfalse;

	EndpointToNetadr( &got->from, &from );
	if ( from.type == NA_BAD )
		return qfalse;

	MSG_Init( &netmsg, data, MAX_MSGLEN );
	netmsg.cursize = (int)got->bytes;
	netmsg.readcount = 0;

	if ( usingSocks && SameEndpoint( &got->from, &socksRelay ) ) {
		struct n_net_endpoint sender = { .ip = { .family = N_NET_IPV4 } };

		if ( got->bytes < SOCKS_UDP_HEADER || data[0] || data[1] || data[2] || data[3] != 1 )
			return qfalse;
		Com_Memcpy( sender.ip.bytes, data + 4, 4 );
		sender.port = data[8] << 8 | data[9];
		EndpointToNetadr( &sender, &from );
		MSG_Init( &netmsg, data + SOCKS_UDP_HEADER, MAX_MSGLEN - SOCKS_UDP_HEADER );
		netmsg.cursize = (int)got->bytes - SOCKS_UDP_HEADER;
	}

	if ( got->bytes >= MAX_MSGLEN ) {
		Com_Printf( "Oversize packet from %s\n", NET_AdrToString( &from ) );
		return qfalse;
	}

	if ( net_dropsim->value > 0.0f && net_dropsim->value <= 100.0f ) {
		// net_dropsim percent of incoming packets get dropped
		if ( rand() < (int)( ( (double)RAND_MAX ) / 100.0 * (double)net_dropsim->value ) )
			return qfalse;
	}

	if ( com_sv_running->integer || com_dedicated->integer )
		Com_RunAndTimeServerPacket( &from, &netmsg );
	else
		CL_PacketEvent( &from, &netmsg );

	return qtrue;
}


static qboolean NET_Event( void )
{
	static byte data[ RECEIVE_BATCH ][ MAX_MSGLEN_BUF ];
	struct n_net_received got[ RECEIVE_BATCH ];
	qboolean delivered = qfalse;
	udpIndex_t index;

	Nocturne_Wait( 0 );

	for ( index = UDP_IP; index < UDP_COUNT; index++ ) {
		n_result count = RECEIVE_BATCH, i;

		if ( !Nocturne_Happened( COMPLETION_NETWORK + index ) )
			continue;

		// 渡したパケットが socket を閉じることがある
		while ( count == RECEIVE_BATCH && udpSockets[ index ] ) {
			struct n_net_receive_list list = { got, RECEIVE_BATCH };

			for ( i = 0; i < RECEIVE_BATCH; i++ )
				got[i] = (struct n_net_received){ .data = data[i], .capacity = MAX_MSGLEN };

			count = n_handle_call( udpSockets[ index ], N_UDP_RECEIVE, &list, sizeof( list ) );
			for ( i = 0; i < count; i++ )
				delivered |= DeliverPacket( &got[i], data[i] );
		}
	}

	return delivered;
}


/*
====================
NET_Sleep

Sleeps timeout microseconds or until something happens on the network

Returns qfalse on network event or qtrue in all other cases
====================
*/
qboolean NET_Sleep( int timeout )
{
	// 着いている物を渡してから待つ
	if ( NET_Event() )
		return qfalse;

	if ( timeout <= 0 )
		return qtrue;

	Nocturne_Wait( n_clock_after( (uint64_t)timeout * N_NS_PER_US ) );

	return NET_Event() ? qfalse : qtrue;
}


/*
====================
UDP の socket を開く

local の住所に立てる。空の住所は、その family の全部の住所。
====================
*/
static n_result OpenSocket( udpIndex_t index, const struct n_net_ip *local, int port )
{
	const n_handle completions = Nocturne_Completions();
	struct n_net_udp_open open = { .local = { .ip = *local, .port = port == PORT_ANY ? 0 : (uint64_t)port } };
	char text[ NET_ADDRSTRMAXLEN ];
	n_result r;

	Com_Printf( local->family == N_NET_IPV6 ? "Opening IP6 socket: [%s]:%i\n" : "Opening IP socket: %s:%i\n",
		FormatIp( local, text, sizeof( text ) ), port );

	if ( !completions )
		return -N_ERR_NO_MEMORY;

	r = n_handle_call( netClass, N_NET_UDP_OPEN, &open, sizeof( open ) );
	if ( r >= 0 ) {
		const n_handle socket = (n_handle)r;

		r = n_handle_watch( socket, N_SOCKET_RECEIVABLE, completions, COMPLETION_NETWORK + index );
		if ( r >= 0 ) {
			udpSockets[ index ] = socket;
			// 見張る前に着いた datagram は知らせが来ないので、一度は受けてみる
			Nocturne_Notice( COMPLETION_NETWORK + index );
		} else {
			n_handle_close( socket );
		}
	}

	if ( r < 0 )
		Com_Printf( "WARNING: can't open the socket, result %i\n", (int)r );
	return r;
}


/*
====================
IPv6 multicast

LAN の server は、link-local の住所を持つ adapter（net_mcast6iface が指せば、その一つ）で群に入る。
====================
*/
static void NET_SetMulticast6( void )
{
	if ( !ParseIp( net_mcast6addr->string, &multicastGroup ) || !( n_net_ip_class( &multicastGroup ) & N_NET_IP_MULTICAST ) ||
			multicastGroup.family != N_NET_IPV6 ) {
		Com_Printf( "WARNING: NET_JoinMulticast6: Incorrect multicast address given, "
			"please set cvar %s to a sane value.\n", net_mcast6addr->name );
		Cvar_SetIntegerValue( net_enabled->name, net_enabled->integer | NET_DISABLEMCAST );
		return;
	}

	multicastGroup.zone = net_mcast6iface->integer;
}


static void MulticastMembership( n_handle socket, qboolean enter )
{
	const struct n_net_address *local;
	struct n_net_join join = { .group = multicastGroup, .join = enter };
	struct n_frame *answer;
	uint64_t i, count;

	join.group.zone = 0;

	answer = LocalAddresses( &local, &count );
	for ( i = 0; i < count; i++ ) {
		n_result r;

		if ( local[i].ip.family != N_NET_IPV6 || !( n_net_ip_class( &local[i].ip ) & N_NET_IP_LINK_LOCAL ) )
			continue;
		if ( multicastGroup.zone && multicastGroup.zone != local[i].adapter )
			continue;

		join.adapter = local[i].adapter;
		r = n_handle_call( socket, N_UDP_JOIN, &join, sizeof( join ) );
		if ( r < 0 && enter )
			Com_Printf( "NET_JoinMulticast6: Couldn't join multicast group, result %i\n", (int)r );
	}
	n_free( answer );
}


void NET_JoinMulticast6( void )
{
	struct n_net_ip local;

	if ( !udpSockets[ UDP_IP6 ] || multicastMember != UDP_COUNT || ( net_enabled->integer & NET_DISABLEMCAST ) )
		return;

	multicastMember = UDP_IP6;

	// 一つの住所だけに立つ socket には、群への datagram が来ない
	if ( ParseIp( net_ip6->string, &local ) && !( n_net_ip_class( &local ) & N_NET_IP_UNSPECIFIED ) ) {
		struct n_net_ip group = multicastGroup;

		group.zone = 0;
		if ( OpenSocket( UDP_MULTICAST6, &group, net_port6->integer ) >= 0 )
			multicastMember = UDP_MULTICAST6;
	}

	MulticastMembership( udpSockets[ multicastMember ], qtrue );
}


void NET_LeaveMulticast6( void )
{
	if ( multicastMember == UDP_COUNT )
		return;

	if ( multicastMember == UDP_MULTICAST6 ) {
		n_handle_close( udpSockets[ UDP_MULTICAST6 ] );
		udpSockets[ UDP_MULTICAST6 ] = 0;
	} else {
		MulticastMembership( udpSockets[ multicastMember ], qfalse );
	}
	multicastMember = UDP_COUNT;
}


/*
====================
NET_OpenSocks

SOCKS5 の server に TCP でつなぎ、UDP の中継を頼む。
====================
*/

// tcp の次の出来事を deadline まで待つ。過ぎれば偽。
static qboolean WaitSocks( uint64_t deadline )
{
	while ( !Nocturne_Happened( COMPLETION_SOCKS ) ) {
		if ( n_clock_monotonic() >= deadline )
			return qfalse;
		Nocturne_Wait( deadline );
	}
	return qtrue;
}


static qboolean SendSocks( n_handle tcp, const byte *data, uint64_t bytes, uint64_t deadline )
{
	while ( bytes ) {
		struct n_net_tcp_send send = { .data = data, .bytes = bytes };
		const n_result r = n_handle_call( tcp, N_TCP_SEND, &send, sizeof( send ) );

		if ( r > 0 ) {
			data += r;
			bytes -= (uint64_t)r;
		} else if ( ( r < 0 && r != -N_ERR_NOT_READY ) || !WaitSocks( deadline ) ) {
			return qfalse;
		}
	}
	return qtrue;
}


static qboolean ReceiveSocks( n_handle tcp, byte *data, uint64_t bytes, uint64_t deadline )
{
	while ( bytes ) {
		struct n_net_tcp_receive receive = { .data = data, .bytes = bytes };
		const n_result r = n_handle_call( tcp, N_TCP_RECEIVE, &receive, sizeof( receive ) );

		if ( r > 0 ) {
			data += r;
			bytes -= (uint64_t)r;
		} else if ( r == 0 || r != -N_ERR_NOT_READY || !WaitSocks( deadline ) ) {
			return qfalse;
		}
	}
	return qtrue;
}


static n_handle ConnectSocks( uint64_t deadline )
{
	const n_handle completions = Nocturne_Completions();
	struct n_net_task *task;
	n_handle tcp = 0;
	n_result r;

	if ( !completions || n_net_connect( 0, netClass, Text( net_socksServer->string ), (uint64_t)net_socksPort->integer,
			completions, COMPLETION_SOCKS, &task ) < 0 )
		return 0;

	while ( ( r = n_net_connect_take( task, &tcp ) ) == -N_ERR_NOT_READY && WaitSocks( deadline ) )
		;
	n_net_task_end( task );
	if ( r < 0 )
		return 0;

	if ( n_handle_watch( tcp, N_SOCKET_RECEIVABLE | N_SOCKET_SENDABLE | N_EVENT_CLOSED, completions, COMPLETION_SOCKS ) < 0 ) {
		n_handle_close( tcp );
		return 0;
	}
	return tcp;
}


// 認証と中継の頼み。失敗すれば理由を返す。
static const char *AskSocks( n_handle tcp, uint64_t deadline )
{
	const byte ulen = (byte)MIN( strlen( net_socksUsername->string ), 255 );
	const byte plen = (byte)MIN( strlen( net_socksPassword->string ), 255 );
	byte buf[ 3 + 255 * 2 ];

	buf[0] = 5;	// SOCKS version
	if ( ulen || plen ) {
		buf[1] = 2;	// method count
		buf[2] = 0;	// method id #00: no authentication
		buf[3] = 2;	// method id #02: username/password
	} else {
		buf[1] = 1;
		buf[2] = 0;
	}
	if ( !SendSocks( tcp, buf, 2 + buf[1], deadline ) || !ReceiveSocks( tcp, buf, 2, deadline ) )
		return "no answer";
	if ( buf[0] != 5 )
		return "bad auth.method response";

	if ( buf[1] == 2 ) {
		buf[0] = 1;	// username/password authentication version
		buf[1] = ulen;
		Com_Memcpy( buf + 2, net_socksUsername->string, ulen );
		buf[ 2 + ulen ] = plen;
		Com_Memcpy( buf + 3 + ulen, net_socksPassword->string, plen );
		if ( !SendSocks( tcp, buf, 3 + ulen + plen, deadline ) || !ReceiveSocks( tcp, buf, 2, deadline ) )
			return "no answer to the authentication";
		if ( buf[0] != 1 || buf[1] != 0 )
			return "authentication failed";
	} else if ( buf[1] != 0 ) {
		return "unsupported auth.method";
	}

	// UDP associate, any address
	Com_Memset( buf, 0, 10 );
	buf[0] = 5;
	buf[1] = 3;
	buf[3] = 1;	// address type: IPv4
	buf[8] = (byte)( net_port->integer >> 8 );
	buf[9] = (byte)net_port->integer;
	if ( !SendSocks( tcp, buf, 10, deadline ) || !ReceiveSocks( tcp, buf, 10, deadline ) )
		return "no answer to the request";
	if ( buf[0] != 5 || buf[1] != 0 )
		return va( "request denied: %i", buf[1] );
	if ( buf[3] != 1 )
		return va( "relay address is not IPV4: %i", buf[3] );

	Com_Memset( &socksRelay, 0, sizeof( socksRelay ) );
	socksRelay.ip.family = N_NET_IPV4;
	Com_Memcpy( socksRelay.ip.bytes, buf + 4, 4 );
	socksRelay.port = buf[8] << 8 | buf[9];
	return NULL;
}


static void NET_OpenSocks( void )
{
	const uint64_t deadline = n_clock_after( SOCKS_WAIT_NS );
	const char *failure = "can't connect";
	n_handle tcp;

	Com_Printf( "Opening connection to SOCKS server.\n" );

	tcp = ConnectSocks( deadline );
	if ( tcp )
		failure = AskSocks( tcp, deadline );

	if ( failure ) {
		Com_Printf( "WARNING: NET_OpenSocks: %s\n", failure );
		if ( tcp )
			n_handle_close( tcp );
		return;
	}

	socksConnection = tcp;
	usingSocks = qtrue;
}


/*
====================
NET_OpenIP
====================
*/

// 空いた port を探すので、幾つもの server をそれぞれ別の port の指定なしで起動できる。
static void OpenFreePort( udpIndex_t index, const cvar_t *address, uint64_t family, const cvar_t *port )
{
	const int first = port->integer;
	struct n_net_ip local;
	int i;

	if ( !*address->string ) {
		local = (struct n_net_ip){ .family = family };
	} else if ( !ParseIp( address->string, &local ) || local.family != family ) {
		Com_Printf( "WARNING: %s is not an address for %s\n", address->string, address->name );
		return;
	}

	for ( i = 0; i < 10; i++ ) {
		if ( OpenSocket( index, &local, first + i ) >= 0 ) {
			Cvar_SetIntegerValue( port->name, first + i );
			return;
		}
	}
	Com_Printf( "WARNING: Couldn't bind to %s.\n", address->name );
}


static void NET_OpenIP( void )
{
	if ( !netClass && n_net_open( 0, &netClass ) < 0 ) {
		netClass = 0;
		Com_Printf( "WARNING: the network is not available.\n" );
		return;
	}

	Sys_ShowIP();

	if ( net_enabled->integer & NET_ENABLEV6 )
		OpenFreePort( UDP_IP6, net_ip6, N_NET_IPV6, net_port6 );

	if ( net_enabled->integer & NET_ENABLEV4 ) {
		OpenFreePort( UDP_IP, net_ip, N_NET_IPV4, net_port );
		if ( udpSockets[ UDP_IP ] && net_socksEnabled->integer )
			NET_OpenSocks();
	}
}


static void NET_CloseIP( void )
{
	udpIndex_t index;

	NET_LeaveMulticast6();

	for ( index = UDP_IP; index < UDP_COUNT; index++ ) {
		if ( udpSockets[ index ] ) {
			n_handle_close( udpSockets[ index ] );
			udpSockets[ index ] = 0;
		}
	}

	if ( socksConnection ) {
		n_handle_close( socksConnection );
		socksConnection = 0;
	}
	usingSocks = qfalse;
}


/*
====================
NET_GetCvars
====================
*/
static cvar_t *NetCvar( const char *name, const char *value, int flags, const char *description, int *modified )
{
	cvar_t *cv = Cvar_Get( name, value, flags );

	Cvar_SetDescription( cv, description );
	*modified += cv->modified;
	cv->modified = qfalse;

	return cv;
}


static qboolean NET_GetCvars( void )
{
	int modified = 0;

	/* End users have it enabled so they can connect to ipv6-only hosts, but ipv4 will be
	 * used if available due to ping */
	net_enabled = NetCvar( "net_enabled", "3", CVAR_LATCH | CVAR_ARCHIVE_ND | CVAR_NORESTART, "Networking options, bitmask:\n"
		" 1 - enable IPv4\n"
		" 2 - enable IPv6\n"
		" 4 - prioritize IPv6 connections over IPv4\n"
		" 8 - disable IPv6 multicast", &modified );
	Cvar_CheckRange( net_enabled, NULL, NULL, CV_INTEGER );

	net_ip = NetCvar( "net_ip", "0.0.0.0", CVAR_LATCH, "Specifies network interface address client should use for outgoing UDP connections using IPv4.", &modified );
	net_port = NetCvar( "net_port", va( "%i", PORT_SERVER ), CVAR_LATCH | CVAR_NORESTART, "The network port to use (IPv4).", &modified );
	Cvar_CheckRange( net_port, "0", "65535", CV_INTEGER );

	net_ip6 = NetCvar( "net_ip6", "::", CVAR_LATCH, "Specifies network interface address client should use for outgoing UDP connections using IPv6.", &modified );
	net_port6 = NetCvar( "net_port6", va( "%i", PORT_SERVER ), CVAR_LATCH | CVAR_NORESTART, "The network port to use (IPv6).", &modified );
	Cvar_CheckRange( net_port6, "0", "65535", CV_INTEGER );

	// Some cvars for configuring multicast options which facilitates scanning for servers on local subnets.
	net_mcast6addr = NetCvar( "net_mcast6addr", NET_MULTICAST_IP6, CVAR_LATCH | CVAR_ARCHIVE_ND, "Multicast address to use for scanning for IPv6 servers on the local network.", &modified );
	net_mcast6iface = NetCvar( "net_mcast6iface", "0", CVAR_LATCH | CVAR_ARCHIVE_ND, "Number of the network adapter to use for scan, 0 - all.", &modified );
	Cvar_CheckRange( net_mcast6iface, "0", NULL, CV_INTEGER );

	net_socksEnabled = NetCvar( "net_socksEnabled", "0", CVAR_LATCH | CVAR_ARCHIVE_ND, "Toggle the use of network socks 5 protocol enabling firewall access (can only be set at initialization time from the OS command line).", &modified );
	Cvar_CheckRange( net_socksEnabled, "0", "1", CV_INTEGER );
	net_socksServer = NetCvar( "net_socksServer", "", CVAR_LATCH | CVAR_ARCHIVE_ND, "Set the address (name or IP number) of the SOCKS server (firewall machine), NOT a Q3ATEST server (can only be set at initialization time from the OS command line).", &modified );
	net_socksPort = NetCvar( "net_socksPort", "1080", CVAR_LATCH | CVAR_ARCHIVE_ND, "Set proxy and/or firewall port, default is 1080 (can only be set at initialization time from the OS command line).", &modified );
	Cvar_CheckRange( net_socksPort, "0", "65535", CV_INTEGER );
	net_socksUsername = NetCvar( "net_socksUsername", "", CVAR_LATCH | CVAR_ARCHIVE_ND, "Variable holds username for socks firewall. Supports no authentication and username/password authentication method. It does NOT support GSS-API method authentication (can only be set at initialization time from the OS command line).", &modified );
	net_socksPassword = NetCvar( "net_socksPassword", "", CVAR_LATCH | CVAR_ARCHIVE_ND, "Variable holds password for socks firewall access. Supports no authentication and username/password authentication method. It does NOT support GSS-API method authentication (can only be set at initialization time from the OS command line).", &modified );

	net_dropsim = Cvar_Get( "net_dropsim", "", CVAR_TEMP );
	Cvar_SetDescription( net_dropsim, "Simulated packet drops." );

	return modified != 0;
}


/*
====================
NET_Config
====================
*/
static void NET_Config( qboolean enableNetworking )
{
	qboolean modified;

	NET_FlushPacketQueue( -99999 );

	// get any latched changes to cvars
	modified = NET_GetCvars();

	if ( !net_enabled->integer )
		enableNetworking = qfalse;

	// if enable state is the same and no cvars were modified, we have nothing to do
	if ( enableNetworking == networkingEnabled && !modified )
		return;

	NET_CloseIP();
	networkingEnabled = enableNetworking;

	if ( enableNetworking ) {
		NET_OpenIP();
		NET_SetMulticast6();
	}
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
