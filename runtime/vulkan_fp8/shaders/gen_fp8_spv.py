import subprocess, sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
OUT = HERE.parent.parent.parent / "bin" / "runtime" / "vulkan_fp8" / "spv"
OUT.mkdir(parents=True, exist_ok=True)
SPIRV_AS = r"C:\VulkanSDK\1.4.357.0\Bin\spirv-as.exe"
SPIRV_VAL = r"C:\VulkanSDK\1.4.357.0\Bin\spirv-val.exe"

def build_gemm_fp8_64x64_lds():
    consts = "\n".join(f"     %uint_{i} = OpConstant %uint {i}" for i in range(5, 16))
    header = r"""               OpCapability Shader
               OpCapability VulkanMemoryModel
               OpCapability Float16
               OpCapability Float8EXT
               OpCapability Float8CooperativeMatrixEXT
               OpCapability CooperativeMatrixKHR
               OpCapability GroupNonUniform
               OpExtension "SPV_KHR_vulkan_memory_model"
               OpExtension "SPV_KHR_cooperative_matrix"
               OpExtension "SPV_EXT_float8"
               OpMemoryModel Logical Vulkan
               OpEntryPoint GLCompute %main "main" %gl_WorkGroupID %gl_LocalInvocationIndex %gl_SubgroupId %bufA %bufB %bufC %pc %ldsA %ldsB
               OpExecutionMode %main LocalSize 128 1 1
               OpDecorate %gl_WorkGroupID BuiltIn WorkgroupId
               OpDecorate %gl_LocalInvocationIndex BuiltIn LocalInvocationIndex
               OpDecorate %gl_SubgroupId BuiltIn SubgroupId
               OpDecorate %_runtimearr_fp8 ArrayStride 1
               OpDecorate %_runtimearr_f32 ArrayStride 4
               OpMemberDecorate %BufFP8 0 Offset 0
               OpDecorate %BufFP8 Block
               OpMemberDecorate %BufF32 0 Offset 0
               OpDecorate %BufF32 Block
               OpMemberDecorate %PC 0 Offset 0
               OpMemberDecorate %PC 1 Offset 4
               OpMemberDecorate %PC 2 Offset 8
               OpDecorate %PC Block
               OpDecorate %bufA DescriptorSet 0
               OpDecorate %bufA Binding 0
               OpDecorate %bufB DescriptorSet 0
               OpDecorate %bufB Binding 1
               OpDecorate %bufC DescriptorSet 0
               OpDecorate %bufC Binding 2

       %void = OpTypeVoid
       %fn_t = OpTypeFunction %void
       %bool = OpTypeBool
       %uint = OpTypeInt 32 0
     %v3uint = OpTypeVector %uint 3
 %_ptr_in_v3 = OpTypePointer Input %v3uint
 %_ptr_in_u  = OpTypePointer Input %uint
%gl_WorkGroupID = OpVariable %_ptr_in_v3 Input
%gl_LocalInvocationIndex = OpVariable %_ptr_in_u Input
%gl_SubgroupId = OpVariable %_ptr_in_u Input

        %fp8 = OpTypeFloat 8 Float8E4M3EXT
        %f32 = OpTypeFloat 32
     %uint_0 = OpConstant %uint 0
     %uint_1 = OpConstant %uint 1
     %uint_2 = OpConstant %uint 2
     %uint_3 = OpConstant %uint 3
     %uint_4 = OpConstant %uint 4
""" + consts + r"""
    %uint_16 = OpConstant %uint 16
    %uint_32 = OpConstant %uint 32
    %uint_48 = OpConstant %uint 48
    %uint_64 = OpConstant %uint 64
    %uint_80 = OpConstant %uint 80
   %uint_3072 = OpConstant %uint 3072
   %uint_2560 = OpConstant %uint 2560
   %uint_wg_scope = OpConstant %uint 2
   %uint_sem_acqrel_wg = OpConstant %uint 264
    %uint_matA = OpConstant %uint 0
    %uint_matB = OpConstant %uint 1
    %uint_matC = OpConstant %uint 2
    %uint_row  = OpConstant %uint 0
     %f32_0    = OpConstant %f32 0.0

   %coopA_t = OpTypeCooperativeMatrixKHR %fp8 %uint_3 %uint_16 %uint_16 %uint_matA
   %coopB_t = OpTypeCooperativeMatrixKHR %fp8 %uint_3 %uint_16 %uint_16 %uint_matB
   %coopC_t = OpTypeCooperativeMatrixKHR %f32 %uint_3 %uint_16 %uint_16 %uint_matC
   %coopC_0 = OpConstantComposite %coopC_t %f32_0

%_arr_ldsA_t = OpTypeArray %fp8 %uint_3072
%_ptr_wg_ldsA = OpTypePointer Workgroup %_arr_ldsA_t
%_ptr_wg_fp8  = OpTypePointer Workgroup %fp8
       %ldsA = OpVariable %_ptr_wg_ldsA Workgroup

%_arr_ldsB_t = OpTypeArray %fp8 %uint_2560
%_ptr_wg_ldsB = OpTypePointer Workgroup %_arr_ldsB_t
       %ldsB = OpVariable %_ptr_wg_ldsB Workgroup

%_runtimearr_fp8 = OpTypeRuntimeArray %fp8
     %BufFP8 = OpTypeStruct %_runtimearr_fp8
%_ptr_ssbo_fp8_buf = OpTypePointer StorageBuffer %BufFP8
%_ptr_ssbo_fp8 = OpTypePointer StorageBuffer %fp8
       %bufA = OpVariable %_ptr_ssbo_fp8_buf StorageBuffer
       %bufB = OpVariable %_ptr_ssbo_fp8_buf StorageBuffer

%_runtimearr_f32 = OpTypeRuntimeArray %f32
     %BufF32 = OpTypeStruct %_runtimearr_f32
%_ptr_ssbo_f32_buf = OpTypePointer StorageBuffer %BufF32
%_ptr_ssbo_f32 = OpTypePointer StorageBuffer %f32
       %bufC = OpVariable %_ptr_ssbo_f32_buf StorageBuffer

         %PC = OpTypeStruct %uint %uint %uint
 %_ptr_pc_t  = OpTypePointer PushConstant %PC
 %_ptr_pc_u  = OpTypePointer PushConstant %uint
         %pc = OpVariable %_ptr_pc_t PushConstant

       %main = OpFunction %void None %fn_t
      %entry = OpLabel
       %wgid = OpLoad %v3uint %gl_WorkGroupID
        %tid = OpLoad %uint %gl_LocalInvocationIndex
       %sgid = OpLoad %uint %gl_SubgroupId
         %pM = OpAccessChain %_ptr_pc_u %pc %uint_0
         %pN = OpAccessChain %_ptr_pc_u %pc %uint_1
         %pK = OpAccessChain %_ptr_pc_u %pc %uint_2
          %M = OpLoad %uint %pM
          %N = OpLoad %uint %pN
          %K = OpLoad %uint %pK

        %wgX = OpCompositeExtract %uint %wgid 0
        %wgY = OpCompositeExtract %uint %wgid 1
       %bx64 = OpIMul %uint %wgX %uint_64
       %by64 = OpIMul %uint %wgY %uint_64

        %sgX = OpBitwiseAnd %uint %sgid %uint_1
        %sgY = OpShiftRightLogical %uint %sgid %uint_1
       %sgC0 = OpIMul %uint %sgX %uint_32
       %sgR0 = OpIMul %uint %sgY %uint_32
       %sgC1 = OpIAdd %uint %sgC0 %uint_16
       %sgR1 = OpIAdd %uint %sgR0 %uint_16

     %aRowL  = OpShiftRightLogical %uint %tid %uint_1
     %aColL0 = OpIMul %uint %tid %uint_16
     %aColL  = OpBitwiseAnd %uint %aColL0 %uint_16
     %aRowG  = OpIAdd %uint %by64 %aRowL
     %aRowG_K = OpIMul %uint %aRowG %K
     %aLdsBase = OpIMul %uint %aRowL %uint_48
     %aLdsOff  = OpIAdd %uint %aLdsBase %aColL

     %bRowL  = OpShiftRightLogical %uint %tid %uint_2
     %tid_m3 = OpBitwiseAnd %uint %tid %uint_3
     %bColL_ok = OpIMul %uint %tid_m3 %uint_16
     %bColG  = OpIAdd %uint %bx64 %bColL_ok
     %bLdsBase = OpIMul %uint %bRowL %uint_80
     %bLdsOff  = OpIAdd %uint %bLdsBase %bColL_ok

               OpBranch %loop_hdr
   %loop_hdr = OpLabel
          %k = OpPhi %uint %uint_0 %entry %k_next %loop_body
       %acc00 = OpPhi %coopC_t %coopC_0 %entry %nacc00 %loop_body
       %acc01 = OpPhi %coopC_t %coopC_0 %entry %nacc01 %loop_body
       %acc10 = OpPhi %coopC_t %coopC_0 %entry %nacc10 %loop_body
       %acc11 = OpPhi %coopC_t %coopC_0 %entry %nacc11 %loop_body
       %cond = OpULessThan %bool %k %K
               OpLoopMerge %loop_end %loop_body None
               OpBranchConditional %cond %loop_body %loop_end

  %loop_body = OpLabel
     %aColG0 = OpIAdd %uint %k %aColL
     %aIdxG0 = OpIAdd %uint %aRowG_K %aColG0
     %bRowG0 = OpIAdd %uint %k %bRowL
     %bRowG0N = OpIMul %uint %bRowG0 %N
     %bIdxG0 = OpIAdd %uint %bRowG0N %bColG
"""
    copies = "\n".join(
        f"""     %ag_{i} = OpIAdd %uint %aIdxG0 %uint_{i}
     %pag_{i} = OpAccessChain %_ptr_ssbo_fp8 %bufA %uint_0 %ag_{i}
     %va_{i}  = OpLoad %fp8 %pag_{i}
     %al_{i}  = OpIAdd %uint %aLdsOff %uint_{i}
     %pal_{i} = OpAccessChain %_ptr_wg_fp8 %ldsA %al_{i}
                OpStore %pal_{i} %va_{i}
     %bg_{i} = OpIAdd %uint %bIdxG0 %uint_{i}
     %pbg_{i} = OpAccessChain %_ptr_ssbo_fp8 %bufB %uint_0 %bg_{i}
     %vb_{i}  = OpLoad %fp8 %pbg_{i}
     %bl_{i}  = OpIAdd %uint %bLdsOff %uint_{i}
     %pbl_{i} = OpAccessChain %_ptr_wg_fp8 %ldsB %bl_{i}
                OpStore %pbl_{i} %vb_{i}"""
        for i in range(16)
    )
    tail = r"""
               OpControlBarrier %uint_wg_scope %uint_wg_scope %uint_sem_acqrel_wg

     %aR0_lds = OpIMul %uint %sgR0 %uint_48
     %aR1_lds = OpIMul %uint %sgR1 %uint_48
     %pa0_0   = OpAccessChain %_ptr_wg_fp8 %ldsA %aR0_lds
     %pa1_0   = OpAccessChain %_ptr_wg_fp8 %ldsA %aR1_lds
     %pb0_0   = OpAccessChain %_ptr_wg_fp8 %ldsB %sgC0
     %pb1_0   = OpAccessChain %_ptr_wg_fp8 %ldsB %sgC1
     %mA0_0   = OpCooperativeMatrixLoadKHR %coopA_t %pa0_0 %uint_row %uint_48
     %mA1_0   = OpCooperativeMatrixLoadKHR %coopA_t %pa1_0 %uint_row %uint_48
     %mB0_0   = OpCooperativeMatrixLoadKHR %coopB_t %pb0_0 %uint_row %uint_80
     %mB1_0   = OpCooperativeMatrixLoadKHR %coopB_t %pb1_0 %uint_row %uint_80
     %t00_0   = OpCooperativeMatrixMulAddKHR %coopC_t %mA0_0 %mB0_0 %acc00
     %t01_0   = OpCooperativeMatrixMulAddKHR %coopC_t %mA0_0 %mB1_0 %acc01
     %t10_0   = OpCooperativeMatrixMulAddKHR %coopC_t %mA1_0 %mB0_0 %acc10
     %t11_0   = OpCooperativeMatrixMulAddKHR %coopC_t %mA1_0 %mB1_0 %acc11

     %aR0_1   = OpIAdd %uint %aR0_lds %uint_16
     %aR1_1   = OpIAdd %uint %aR1_lds %uint_16
     %b16_off = OpIMul %uint %uint_16 %uint_80
     %bC0_1   = OpIAdd %uint %b16_off %sgC0
     %bC1_1   = OpIAdd %uint %b16_off %sgC1
     %pa0_1   = OpAccessChain %_ptr_wg_fp8 %ldsA %aR0_1
     %pa1_1   = OpAccessChain %_ptr_wg_fp8 %ldsA %aR1_1
     %pb0_1   = OpAccessChain %_ptr_wg_fp8 %ldsB %bC0_1
     %pb1_1   = OpAccessChain %_ptr_wg_fp8 %ldsB %bC1_1
     %mA0_1   = OpCooperativeMatrixLoadKHR %coopA_t %pa0_1 %uint_row %uint_48
     %mA1_1   = OpCooperativeMatrixLoadKHR %coopA_t %pa1_1 %uint_row %uint_48
     %mB0_1   = OpCooperativeMatrixLoadKHR %coopB_t %pb0_1 %uint_row %uint_80
     %mB1_1   = OpCooperativeMatrixLoadKHR %coopB_t %pb1_1 %uint_row %uint_80
     %nacc00  = OpCooperativeMatrixMulAddKHR %coopC_t %mA0_1 %mB0_1 %t00_0
     %nacc01  = OpCooperativeMatrixMulAddKHR %coopC_t %mA0_1 %mB1_1 %t01_0
     %nacc10  = OpCooperativeMatrixMulAddKHR %coopC_t %mA1_1 %mB0_1 %t10_0
     %nacc11  = OpCooperativeMatrixMulAddKHR %coopC_t %mA1_1 %mB1_1 %t11_0

               OpControlBarrier %uint_wg_scope %uint_wg_scope %uint_sem_acqrel_wg
     %k_next  = OpIAdd %uint %k %uint_32
               OpBranch %loop_hdr

   %loop_end = OpLabel
     %cR0 = OpIAdd %uint %by64 %sgR0
     %cR1 = OpIAdd %uint %by64 %sgR1
     %cC0 = OpIAdd %uint %bx64 %sgC0
     %cC1 = OpIAdd %uint %bx64 %sgC1
     %cR0N = OpIMul %uint %cR0 %N
     %cR1N = OpIMul %uint %cR1 %N
     %i00 = OpIAdd %uint %cR0N %cC0
     %i01 = OpIAdd %uint %cR0N %cC1
     %i10 = OpIAdd %uint %cR1N %cC0
     %i11 = OpIAdd %uint %cR1N %cC1
     %p00 = OpAccessChain %_ptr_ssbo_f32 %bufC %uint_0 %i00
     %p01 = OpAccessChain %_ptr_ssbo_f32 %bufC %uint_0 %i01
     %p10 = OpAccessChain %_ptr_ssbo_f32 %bufC %uint_0 %i10
     %p11 = OpAccessChain %_ptr_ssbo_f32 %bufC %uint_0 %i11
            OpCooperativeMatrixStoreKHR %p00 %acc00 %uint_row %N
            OpCooperativeMatrixStoreKHR %p01 %acc01 %uint_row %N
            OpCooperativeMatrixStoreKHR %p10 %acc10 %uint_row %N
            OpCooperativeMatrixStoreKHR %p11 %acc11 %uint_row %N
            OpReturn
            OpFunctionEnd
"""
    asm = OUT / "gemm_fp8_64x64_lds.spvasm"
    spv = OUT / "gemm_fp8_64x64_lds.spv"
    asm.write_text(header + copies + tail, encoding="utf-8")
    subprocess.run([SPIRV_AS, "--target-env", "vulkan1.3", str(asm), "-o", str(spv)], check=True)
    subprocess.run([SPIRV_VAL, "--target-env", "vulkan1.3", str(spv)], check=True)
    asm.unlink(missing_ok=True)
    print("OK:", spv)

def build_gemm_fp8_32x32():
    consts = "\n".join(f"     %uint_{i} = OpConstant %uint {i}" for i in range(4, 16))
    header = r"""               OpCapability Shader
               OpCapability VulkanMemoryModel
               OpCapability Float16
               OpCapability Float8EXT
               OpCapability Float8CooperativeMatrixEXT
               OpCapability CooperativeMatrixKHR
               OpCapability GroupNonUniform
               OpExtension "SPV_KHR_vulkan_memory_model"
               OpExtension "SPV_KHR_cooperative_matrix"
               OpExtension "SPV_EXT_float8"
               OpMemoryModel Logical Vulkan
               OpEntryPoint GLCompute %main "main" %gl_WorkGroupID %gl_LocalInvocationIndex %gl_SubgroupId %bufA %bufB %bufC %pc %ldsA %ldsB
               OpExecutionMode %main LocalSize 128 1 1
               OpDecorate %gl_WorkGroupID BuiltIn WorkgroupId
               OpDecorate %gl_LocalInvocationIndex BuiltIn LocalInvocationIndex
               OpDecorate %gl_SubgroupId BuiltIn SubgroupId
               OpDecorate %_runtimearr_fp8 ArrayStride 1
               OpDecorate %_runtimearr_f32 ArrayStride 4
               OpMemberDecorate %BufFP8 0 Offset 0
               OpDecorate %BufFP8 Block
               OpMemberDecorate %BufF32 0 Offset 0
               OpDecorate %BufF32 Block
               OpMemberDecorate %PC 0 Offset 0
               OpMemberDecorate %PC 1 Offset 4
               OpMemberDecorate %PC 2 Offset 8
               OpDecorate %PC Block
               OpDecorate %bufA DescriptorSet 0
               OpDecorate %bufA Binding 0
               OpDecorate %bufB DescriptorSet 0
               OpDecorate %bufB Binding 1
               OpDecorate %bufC DescriptorSet 0
               OpDecorate %bufC Binding 2

       %void = OpTypeVoid
       %fn_t = OpTypeFunction %void
       %bool = OpTypeBool
       %uint = OpTypeInt 32 0
     %v3uint = OpTypeVector %uint 3
 %_ptr_in_v3 = OpTypePointer Input %v3uint
 %_ptr_in_u  = OpTypePointer Input %uint
%gl_WorkGroupID = OpVariable %_ptr_in_v3 Input
%gl_LocalInvocationIndex = OpVariable %_ptr_in_u Input
%gl_SubgroupId  = OpVariable %_ptr_in_u Input

        %fp8 = OpTypeFloat 8 Float8E4M3EXT
        %f32 = OpTypeFloat 32
     %uint_0 = OpConstant %uint 0
     %uint_1 = OpConstant %uint 1
     %uint_2 = OpConstant %uint 2
     %uint_3 = OpConstant %uint 3
""" + consts + r"""
    %uint_16 = OpConstant %uint 16
    %uint_32 = OpConstant %uint 32
    %uint_48 = OpConstant %uint 48
   %uint_1536 = OpConstant %uint 1536
   %uint_wg_scope = OpConstant %uint 2
   %uint_sem_acqrel_wg = OpConstant %uint 264
    %uint_matA = OpConstant %uint 0
    %uint_matB = OpConstant %uint 1
    %uint_matC = OpConstant %uint 2
    %uint_row  = OpConstant %uint 0
     %f32_0    = OpConstant %f32 0.0

   %coopA_t = OpTypeCooperativeMatrixKHR %fp8 %uint_3 %uint_16 %uint_16 %uint_matA
   %coopB_t = OpTypeCooperativeMatrixKHR %fp8 %uint_3 %uint_16 %uint_16 %uint_matB
   %coopC_t = OpTypeCooperativeMatrixKHR %f32 %uint_3 %uint_16 %uint_16 %uint_matC
   %coopC_0 = OpConstantComposite %coopC_t %f32_0

%_arr_lds_t  = OpTypeArray %fp8 %uint_1536
%_ptr_wg_lds = OpTypePointer Workgroup %_arr_lds_t
%_ptr_wg_fp8 = OpTypePointer Workgroup %fp8
       %ldsA = OpVariable %_ptr_wg_lds Workgroup
       %ldsB = OpVariable %_ptr_wg_lds Workgroup

%_runtimearr_fp8 = OpTypeRuntimeArray %fp8
     %BufFP8 = OpTypeStruct %_runtimearr_fp8
%_ptr_ssbo_fp8_buf = OpTypePointer StorageBuffer %BufFP8
%_ptr_ssbo_fp8 = OpTypePointer StorageBuffer %fp8
       %bufA = OpVariable %_ptr_ssbo_fp8_buf StorageBuffer
       %bufB = OpVariable %_ptr_ssbo_fp8_buf StorageBuffer

%_runtimearr_f32 = OpTypeRuntimeArray %f32
     %BufF32 = OpTypeStruct %_runtimearr_f32
%_ptr_ssbo_f32_buf = OpTypePointer StorageBuffer %BufF32
%_ptr_ssbo_f32 = OpTypePointer StorageBuffer %f32
       %bufC = OpVariable %_ptr_ssbo_f32_buf StorageBuffer

         %PC = OpTypeStruct %uint %uint %uint
 %_ptr_pc_t  = OpTypePointer PushConstant %PC
 %_ptr_pc_u  = OpTypePointer PushConstant %uint
         %pc = OpVariable %_ptr_pc_t PushConstant

       %main = OpFunction %void None %fn_t
      %entry = OpLabel
       %wgid = OpLoad %v3uint %gl_WorkGroupID
        %tid = OpLoad %uint %gl_LocalInvocationIndex
       %sgid = OpLoad %uint %gl_SubgroupId
         %pM = OpAccessChain %_ptr_pc_u %pc %uint_0
         %pN = OpAccessChain %_ptr_pc_u %pc %uint_1
         %pK = OpAccessChain %_ptr_pc_u %pc %uint_2
          %M = OpLoad %uint %pM
          %N = OpLoad %uint %pN
          %K = OpLoad %uint %pK

        %wgX = OpCompositeExtract %uint %wgid 0
        %wgY = OpCompositeExtract %uint %wgid 1
        %sgX = OpBitwiseAnd %uint %sgid %uint_1
        %sgY = OpShiftRightLogical %uint %sgid %uint_1
       %bx32 = OpIMul %uint %wgX %uint_32
       %by32 = OpIMul %uint %wgY %uint_32
       %sx16 = OpIMul %uint %sgX %uint_16
       %sy16 = OpIMul %uint %sgY %uint_16
       %col0 = OpIAdd %uint %bx32 %sx16
       %row0 = OpIAdd %uint %by32 %sy16

     %rowL   = OpShiftRightLogical %uint %tid %uint_2
     %tid_m3 = OpBitwiseAnd %uint %tid %uint_3
     %colL   = OpIMul %uint %tid_m3 %uint_8
     %aRowG  = OpIAdd %uint %by32 %rowL
     %aRowG_K = OpIMul %uint %aRowG %K
     %bColG  = OpIAdd %uint %bx32 %colL
     %ldsBase = OpIMul %uint %rowL %uint_48
     %ldsOff = OpIAdd %uint %ldsBase %colL

               OpBranch %loop_hdr
   %loop_hdr = OpLabel
          %k = OpPhi %uint %uint_0 %entry %k_next %loop_body
        %acc = OpPhi %coopC_t %coopC_0 %entry %acc_next %loop_body
       %cond = OpULessThan %bool %k %K
               OpLoopMerge %loop_end %loop_body None
               OpBranchConditional %cond %loop_body %loop_end

  %loop_body = OpLabel
     %aColG0 = OpIAdd %uint %k %colL
     %aIdxG0 = OpIAdd %uint %aRowG_K %aColG0
     %bRowG0 = OpIAdd %uint %k %rowL
     %bRowG0N = OpIMul %uint %bRowG0 %N
     %bIdxG0 = OpIAdd %uint %bRowG0N %bColG
"""
    copies = "\n".join(
        f"""     %ag_{i} = OpIAdd %uint %aIdxG0 %uint_{i}
     %pag_{i} = OpAccessChain %_ptr_ssbo_fp8 %bufA %uint_0 %ag_{i}
     %va_{i}  = OpLoad %fp8 %pag_{i}
     %al_{i}  = OpIAdd %uint %ldsOff %uint_{i}
     %pal_{i} = OpAccessChain %_ptr_wg_fp8 %ldsA %al_{i}
                OpStore %pal_{i} %va_{i}
     %bg_{i} = OpIAdd %uint %bIdxG0 %uint_{i}
     %pbg_{i} = OpAccessChain %_ptr_ssbo_fp8 %bufB %uint_0 %bg_{i}
     %vb_{i}  = OpLoad %fp8 %pbg_{i}
     %pbl_{i} = OpAccessChain %_ptr_wg_fp8 %ldsB %al_{i}
                OpStore %pbl_{i} %vb_{i}"""
        for i in range(8)
    )
    tail = r"""
               OpControlBarrier %uint_wg_scope %uint_wg_scope %uint_sem_acqrel_wg

     %aR_lds = OpIMul %uint %sy16 %uint_48
     %pa_0   = OpAccessChain %_ptr_wg_fp8 %ldsA %aR_lds
     %pb_0   = OpAccessChain %_ptr_wg_fp8 %ldsB %sx16
     %mA_0   = OpCooperativeMatrixLoadKHR %coopA_t %pa_0 %uint_row %uint_48
     %mB_0   = OpCooperativeMatrixLoadKHR %coopB_t %pb_0 %uint_row %uint_48
     %acc_m  = OpCooperativeMatrixMulAddKHR %coopC_t %mA_0 %mB_0 %acc

     %aR_1   = OpIAdd %uint %aR_lds %uint_16
     %b16_off = OpIMul %uint %uint_16 %uint_48
     %bC_1   = OpIAdd %uint %b16_off %sx16
     %pa_1   = OpAccessChain %_ptr_wg_fp8 %ldsA %aR_1
     %pb_1   = OpAccessChain %_ptr_wg_fp8 %ldsB %bC_1
     %mA_1   = OpCooperativeMatrixLoadKHR %coopA_t %pa_1 %uint_row %uint_48
     %mB_1   = OpCooperativeMatrixLoadKHR %coopB_t %pb_1 %uint_row %uint_48
     %acc_next = OpCooperativeMatrixMulAddKHR %coopC_t %mA_1 %mB_1 %acc_m

               OpControlBarrier %uint_wg_scope %uint_wg_scope %uint_sem_acqrel_wg
     %k_next = OpIAdd %uint %k %uint_32
               OpBranch %loop_hdr

   %loop_end = OpLabel
     %r_mulN = OpIMul %uint %row0 %N
       %idxC = OpIAdd %uint %r_mulN %col0
       %ptrC = OpAccessChain %_ptr_ssbo_f32 %bufC %uint_0 %idxC
               OpCooperativeMatrixStoreKHR %ptrC %acc %uint_row %N
               OpReturn
               OpFunctionEnd
"""
    asm = OUT / "gemm_fp8_32x32.spvasm"
    spv = OUT / "gemm_fp8_32x32.spv"
    asm.write_text(header + copies + tail, encoding="utf-8")
    subprocess.run([SPIRV_AS, "--target-env", "vulkan1.3", str(asm), "-o", str(spv)], check=True)
    subprocess.run([SPIRV_VAL, "--target-env", "vulkan1.3", str(spv)], check=True)
    asm.unlink(missing_ok=True)
    print("OK:", spv)

if __name__ == "__main__":
    build_gemm_fp8_64x64_lds()
    build_gemm_fp8_32x32()
