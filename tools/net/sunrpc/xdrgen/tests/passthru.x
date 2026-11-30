%#include <rpc/auth_sys.h>
%typedef struct authsys_parms authsys_parms;

%/*
% * Between definitions
% */
const PT_MAX = 8;

enum pt_kind {
	PT_FIRST = 1,
%	/* Inside an enum body */
	PT_SECOND = 2
};

struct pt_args {
%	/* Ahead of the first member */
	unsigned int	count;
%#define PT_INSIDE_A_STRUCT 1
	opaque		data<PT_MAX>;
};

union pt_res switch (pt_kind kind) {
case PT_FIRST:
%	/* Inside a union arm */
	unsigned int	value;
default:
	void;
};

program PT_PROGRAM {
	version PT_V1 {
%		/* Inside a version body */
		pt_res PT_OP(pt_args) = 1;
	} = 1;
} = 200000;
