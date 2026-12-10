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

// Nocturne のファイルとパス。
// fs_basepath は、このプログラムを起動したノード（起動のフレームの program）の表示のパスで、データもその下に書く
// （fs_homepath は空で、fs_basepath と同じになる）。OS のパスは、そのノードの下の物だけを、ノードのハンドルからの
// 相対の名前で開く（ISO C の fopen と同じ解き方：Nocturne の docs/nocturne-native-abi.md の §3）。

#include "../qcommon/q_shared.h"
#include "../qcommon/qcommon.h"

#include "nocturne_local.h"

// 新しく作るフォルダーの型。中身を整理するだけの入れ物で、イメージを読み込まない。
#define FOLDER_TYPE "node_general"


n_result Nocturne_Query( n_handle h, n_text name, struct n_schema schema, uint64_t min_payload, struct n_frame **out )
{
	uint64_t capacity = sizeof( struct n_frame ) + min_payload + 256;

	for ( ;; ) {
		struct n_frame *frame;
		n_result r = n_alloc( capacity, 8, (void **)&frame );

		if ( r < 0 )
			return r;
		r = n_handle_query( h, name, frame, capacity );
		if ( r >= 0 && (uint64_t)r > capacity ) {
			n_free( frame );
			capacity = (uint64_t)r;
			continue;
		}
		if ( r < 0 || !n_frame_fits( frame, capacity ) || !n_frame_is( frame, schema ) || frame->payload_bytes < min_payload ) {
			n_free( frame );
			return r < 0 ? r : -N_ERR_CORRUPT;
		}
		*out = frame;
		return 0;
	}
}


/*
=================
Sys_Pwd

このプログラムを起動したノードの表示のパス。
=================
*/
const char *Sys_Pwd( void )
{
	static char pwd[ MAX_OSPATH ];
	struct n_frame *frame;

	if ( pwd[0] )
		return pwd;

	if ( Nocturne_Query( n_process_startup()->program, N_TEXT( N_STORE_QUERY_PATH ), N_STORE_PATH_SCHEMA,
			sizeof( struct n_store_path ), &frame ) >= 0 ) {
		const struct n_store_path *answer = n_frame_payload( frame );

		if ( n_frame_slice_fits( frame, answer->path, 1 ) ) {
			n_text path = n_frame_text( frame, answer->path );

			if ( path.byte_len < sizeof( pwd ) ) {
				memcpy( pwd, path.utf8_ptr, path.byte_len );
				pwd[ path.byte_len ] = '\0';
			}
		}
		n_free( frame );
	}

	return pwd;
}


n_result Nocturne_OpenPath( const char *ospath, uint64_t access, const struct n_frames *frames, n_handle *out )
{
	const char *base = Sys_Pwd();
	const size_t baseLength = strlen( base );
	char name[ MAX_OSPATH * 2 ];
	size_t length = 0;
	const char *s;

	if ( !baseLength || Q_stricmpn( ospath, base, (int)baseLength ) )
		return -N_ERR_NOT_FOUND;
	s = ospath + baseLength;
	if ( *s != '\0' && *s != '\\' && *s != '/' )
		return -N_ERR_NOT_FOUND;

	// ノードからの名前は \ で区切る
	while ( *s == '\\' || *s == '/' )
		s++;
	for ( ; *s; s++ ) {
		if ( length + 1 >= sizeof( name ) )
			return -N_ERR_TOO_LARGE;
		name[ length++ ] = ( *s == '/' ) ? '\\' : *s;
	}
	while ( length && name[ length - 1 ] == '\\' )
		length--;

	if ( length == 0 )
		return n_handle_duplicate( n_process_startup()->program, access, out );

	return n_handle_open( n_process_startup()->program, (n_text){ (const uint8_t *)name, length }, access, frames, out );
}


// ospath の物の問い "info" を読む。無ければ偽。
static qboolean PathInfo( const char *ospath, qboolean *isFile, uint64_t *size, int64_t *modified )
{
	struct n_frame *frame;
	const struct n_store_info *info;
	n_handle h;
	n_text type;

	if ( Nocturne_OpenPath( ospath, N_STORE_ACCESS_READ | N_ACCESS_QUERY, NULL, &h ) < 0 )
		return qfalse;
	if ( Nocturne_Query( h, N_TEXT( N_STORE_QUERY_INFO ), N_STORE_INFO_SCHEMA, sizeof( struct n_store_info ), &frame ) < 0 ) {
		n_handle_close( h );
		return qfalse;
	}
	n_handle_close( h );

	info = n_frame_payload( frame );
	type = n_frame_slice_fits( frame, info->type, 1 ) ? n_frame_text( frame, info->type ) : (n_text){ 0 };
	*isFile = ( type.byte_len == sizeof( N_TYPE_FILE ) - 1 && !memcmp( type.utf8_ptr, N_TYPE_FILE, type.byte_len ) ) ? qtrue : qfalse;
	if ( size )
		*size = info->size;
	if ( modified )
		*modified = info->modified;
	n_free( frame );
	return qtrue;
}


// 作る時の引数の NFrame：中身は struct n_store_open と、その後ろの型の名前。
typedef struct {
	struct n_store_open	open;
	char				type[ ( sizeof( FOLDER_TYPE ) + 7 ) & ~7 ];
} folderCreate_t;
typedef N_FRAME_OF( folderCreate_t ) folderCreateFrame_t;

qboolean Sys_Mkdir( const char *path )
{
	const folderCreateFrame_t params = {
		.head = n_frame_head( N_STORE_OPEN_SCHEMA, sizeof( folderCreate_t ), 0 ),
		.payload = {
			.open = {
				.flags = N_STORE_OPEN_CREATE,
				.type = { offsetof( folderCreateFrame_t, payload.type ), sizeof( FOLDER_TYPE ) - 1 },
			},
			.type = FOLDER_TYPE,
		},
	};
	const struct n_frames frames = { .params = &params.head, .params_bytes = sizeof( params ) };
	qboolean isFile;
	n_handle h;

	if ( PathInfo( path, &isFile, NULL, NULL ) )
		return isFile ? qfalse : qtrue;

	if ( Nocturne_OpenPath( path, N_STORE_ACCESS_READ | N_STORE_ACCESS_WRITE, &frames, &h ) < 0 )
		return qfalse;
	n_handle_close( h );
	return qtrue;
}


/*
=================
Sys_FOpen

ISO の fopen。ただしノードはファイルとして開かない。
=================
*/
FILE *Sys_FOpen( const char *ospath, const char *mode )
{
	qboolean isFile;

	if ( PathInfo( ospath, &isFile, NULL, NULL ) && !isFile )
		return NULL;

	return fopen( ospath, mode );
}


// ファイルに読むだけの属性は無い。
qboolean Sys_ResetReadOnlyAttribute( const char *ospath )
{
	(void)ospath;
	return qfalse;
}


const char *Sys_DefaultBasePath( void )
{
	return Sys_Pwd();
}


// 空：利用者のデータも、このプログラムのノードの下（fs_basepath）に置く。
const char *Sys_DefaultHomePath( void )
{
	return "";
}


// Quake 3 は、ほかの場所へ入れる店では配られない。
const char *Sys_SteamPath( void )
{
	return "";
}


/*
=================
Sys_GetFileStats
=================
*/
qboolean Sys_GetFileStats( const char *filename, fileOffset_t *size, fileTime_t *mtime, fileTime_t *ctime )
{
	qboolean isFile;
	uint64_t bytes;
	int64_t modified;

	if ( PathInfo( filename, &isFile, &bytes, &modified ) && isFile ) {
		*size = (fileOffset_t)bytes;
		*mtime = *ctime = (fileTime_t)( modified / N_NS_PER_S );
		return qtrue;
	}

	*size = 0;
	*mtime = *ctime = 0;
	return qfalse;
}


/*
=================
一覧
=================
*/

// ノード node の子を一つずつ visit に渡す（N_STORE_LIST）。visit が偽を返せば止める。
static void ListChildren( n_handle node, qboolean ( *visit )( void *context, const char *name, qboolean isFolder ), void *context )
{
	uint64_t capacity = n_memory_page_bytes();
	uint8_t *buffer = malloc( capacity );
	char after[ MAX_OSPATH ];
	uint64_t afterBytes = 0;

	if ( !buffer )
		return;

	for ( ;; ) {
		uint64_t more = 0, i;
		const struct n_io_sqe sqe = { .op = N_STORE_LIST, .handle = node,
			.args = { (uint64_t)(uintptr_t)after, afterBytes, (uint64_t)(uintptr_t)buffer, capacity } };
		const struct n_frame *frame = (const struct n_frame *)buffer;
		const struct n_store_child *children;
		n_result r = n_io_call( &sqe, &more );

		if ( r == -N_ERR_TOO_LARGE ) {
			uint8_t *bigger = realloc( buffer, capacity * 2 );
			if ( !bigger )
				break;
			buffer = bigger;
			capacity *= 2;
			continue;
		}
		if ( r <= 0 || !n_frame_fits( frame, capacity ) || !n_frame_is( frame, N_STORE_LIST_SCHEMA ) )
			break;
		children = n_frame_array( frame, (struct n_frame_slice){ sizeof( *frame ), (uint64_t)r }, sizeof( *children ) );
		if ( !children )
			break;

		for ( i = 0; i < (uint64_t)r; i++ ) {
			char name[ MAX_OSPATH ];
			n_text text, type;

			if ( !n_frame_slice_fits( frame, children[i].name, 1 ) || !n_frame_slice_fits( frame, children[i].type, 1 ) )
				continue;
			text = n_frame_text( frame, children[i].name );
			type = n_frame_text( frame, children[i].type );
			if ( text.byte_len >= sizeof( name ) )
				continue;
			memcpy( name, text.utf8_ptr, text.byte_len );
			name[ text.byte_len ] = '\0';
			memcpy( after, name, text.byte_len + 1 );
			afterBytes = text.byte_len;

			if ( !visit( context, name, ( type.byte_len == sizeof( N_TYPE_FILE ) - 1 &&
					!memcmp( type.utf8_ptr, N_TYPE_FILE, type.byte_len ) ) ? qfalse : qtrue ) ) {
				more = 0;
				break;
			}
		}
		if ( !more )
			break;
	}

	free( buffer );
}


typedef struct {
	const char	*directory;
	const char	*subdir;
	const char	*extension;
	const char	*filter;
	char		**list;
	int			maxfiles;
	int			subdirs;
	int			nfiles;
	int			extLen;
	qboolean	hasPatterns;
	qboolean	dironly;
} listing_t;

static void Sys_ListExtFiles( listing_t *l );

static qboolean VisitEntry( void *context, const char *name, qboolean isFolder )
{
	listing_t *l = context;
	char filename[ MAX_OSPATH * 2 ];

	if ( isFolder ) {
		// handle recursion
		if ( l->subdirs > 0 ) {
			char subdir2[ MAX_OSPATH * 2 + MAX_QPATH + 1 ];
			listing_t child = *l;

			if ( *l->subdir != '\0' ) {
				Com_sprintf( subdir2, sizeof( subdir2 ), "%s/%s", l->subdir, name );
			} else {
				Q_strncpyz( subdir2, name, sizeof( subdir2 ) );
			}
			if ( l->nfiles >= l->maxfiles ) {
				return qfalse;
			}
			child.subdir = subdir2;
			child.list = l->list + l->nfiles;
			child.maxfiles = l->maxfiles - l->nfiles;
			child.subdirs = l->subdirs - 1;
			child.nfiles = 0;
			Sys_ListExtFiles( &child );
			l->nfiles += child.nfiles;
		}
		if ( !l->dironly ) {
			return qtrue;
		}
	} else if ( l->dironly ) {
		return qtrue;
	}

	if ( *l->subdir != '\0' ) {
		Com_sprintf( filename, sizeof( filename ), "%s/%s", l->subdir, name );
	} else {
		Q_strncpyz( filename, name, sizeof( filename ) );
	}
	if ( l->filter != NULL && *l->filter != '\0' ) {
		if ( !Com_FilterPath( l->filter, filename ) ) {
			return qtrue;
		}
	} else if ( *l->extension != '\0' ) {
		if ( l->hasPatterns ) {
			const char *x = strrchr( name, '.' );
			if ( x == NULL || !Com_FilterExt( l->extension, x + 1 ) ) {
				return qtrue;
			}
		} else {
			// check for exact extension
			const int length = (int)strlen( name );
			if ( length < l->extLen || Q_stricmp( name + length - l->extLen, l->extension ) ) {
				return qtrue;
			}
		}
	}
	if ( l->nfiles >= l->maxfiles ) {
		return qfalse;
	}
	l->list[ l->nfiles++ ] = FS_CopyString( filename );
	return qtrue;
}


static void Sys_ListExtFiles( listing_t *l )
{
	char search[ MAX_OSPATH * 2 + MAX_QPATH + 1 ];
	n_handle node;

	if ( *l->subdir != '\0' ) {
		Com_sprintf( search, sizeof( search ), "%s%c%s", l->directory, PATH_SEP, l->subdir );
	} else {
		Q_strncpyz( search, l->directory, sizeof( search ) );
	}

	if ( Nocturne_OpenPath( search, N_STORE_ACCESS_READ, NULL, &node ) < 0 )
		return;
	ListChildren( node, VisitEntry, l );
	n_handle_close( node );
}


char **Sys_ListFiles( const char *directory, const char *extension, const char *filter, int *numfiles, int subdirs )
{
	char	**listCopy;
	char	*list[ MAX_FOUND_FILES ];
	listing_t l;
	int		i;

	if ( extension == NULL ) {
		extension = "";
	}

	Com_Memset( &l, 0, sizeof( l ) );
	l.directory = directory;
	l.subdir = "";
	l.filter = filter;
	l.list = list;
	l.maxfiles = ARRAY_LEN( list );
	l.subdirs = subdirs;

	if ( extension[0] == '/' && extension[1] == 0 ) {
		extension = "";
		l.dironly = qtrue;
	}
	l.extLen = (int)strlen( extension );
	l.hasPatterns = Com_HasPatterns( extension ); // contains either '?' or '*'
	if ( l.hasPatterns && extension[0] == '.' && extension[1] != '\0' ) {
		extension++;
	}
	l.extension = extension;

	Sys_ListExtFiles( &l );

	// copy list from stack, reserve extra space for NULL
	listCopy = Z_Malloc( ( l.nfiles + 1 ) * sizeof( listCopy[0] ) );
	for ( i = 0; i < l.nfiles; i++ ) {
		listCopy[i] = list[i];
	}
	listCopy[i] = NULL;

	if ( l.nfiles > 1 ) {
		Com_SortList( listCopy, l.nfiles - 1 );
	}

	*numfiles = l.nfiles;
	return listCopy;
}


void Sys_FreeFileList( char **list )
{
	int i;

	if ( !list ) {
		return;
	}

	for ( i = 0; list[i]; i++ ) {
		Z_Free( list[i] );
	}

	Z_Free( list );
}
