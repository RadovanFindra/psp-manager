	.set noreorder

#include "pspstub.s"

	STUB_START "PspdlUsb",0x40090000,0x00050005
	STUB_FUNC  0x0E376139,pdusbStart
	STUB_FUNC  0x07011430,pdusbStop
	STUB_FUNC  0xFD8FBB92,pdusbState
	STUB_FUNC  0xD9BD4C65,pdusbRead
	STUB_FUNC  0xE6009DA4,pdusbWrite
	STUB_END
