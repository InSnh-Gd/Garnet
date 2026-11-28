SOFTFLOAT_C_SRCS := $(addprefix $(SOFTFLOAT_DIR)/, \
    adddf3.c addsf3.c subdf3.c subsf3.c muldf3.c mulsf3.c divdf3.c divsf3.c \
    comparedf2.c comparesf2.c extendsfdf2.c truncdfsf2.c \
    fixdfsi.c fixdfdi.c fixunsdfsi.c fixunsdfdi.c \
    fixsfsi.c fixsfdi.c fixunssfsi.c fixunssfdi.c \
    floatsidf.c floatdidf.c floatunsidf.c floatundidf.c \
    floatsisf.c floatdisf.c floatunsisf.c floatundisf.c \
    fp_mode.c)
SOFTFLOAT_CPPFLAGS := -I$(SOFTFLOAT_DIR) -D__SOFTFP__ -DVISIBILITY_HIDDEN
