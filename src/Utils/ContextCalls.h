#pragma once
// (54k) The ID3D11DeviceContext calls nothing timed before: vtable slot, method, kind. X(slot, method, kind). One list for the hooks
// (ContextTiming.cpp) and for tools/context_calls_test.cpp, which checks every slot against the SDK's own vtable struct and measures the cost.
//
// Timed elsewhere, as before: 12 - 15, 20, 21, 39 - 42, 46 - 48, 111 (driver_*), 29, 50 - 54, 57 (driver_misc_*).
// Not timed: the Get* calls (they copy our own bookkeeping), and the ID3D11DeviceContext1+ methods: the game has none of them and ours are
// the grass path's constant-buffer binds. Device Create* calls are dev_create_*; Present is eng_present_ms / present_wait_ms.

#define CS_CONTEXT_CALLS(X)                                    \
	X(7, VSSetConstantBuffers, Constants)                      \
	X(8, PSSetShaderResources, Resources)                      \
	X(9, PSSetShader, Shaders)                                 \
	X(10, PSSetSamplers, Samplers)                             \
	X(11, VSSetShader, Shaders)                                \
	X(16, PSSetConstantBuffers, Constants)                     \
	X(17, IASetInputLayout, InputAssembler)                    \
	X(18, IASetVertexBuffers, InputAssembler)                  \
	X(19, IASetIndexBuffer, InputAssembler)                    \
	X(22, GSSetConstantBuffers, Constants)                     \
	X(23, GSSetShader, Shaders)                                \
	X(24, IASetPrimitiveTopology, InputAssembler)              \
	X(25, VSSetShaderResources, Resources)                     \
	X(26, VSSetSamplers, Samplers)                             \
	X(27, Begin, Queries)                                      \
	X(28, End, Queries)                                        \
	X(30, SetPredication, Queries)                             \
	X(31, GSSetShaderResources, Resources)                     \
	X(32, GSSetSamplers, Samplers)                             \
	X(33, OMSetRenderTargets, OutputMerger)                    \
	X(34, OMSetRenderTargetsAndUnorderedAccessViews, OutputMerger) \
	X(35, OMSetBlendState, OutputMerger)                       \
	X(36, OMSetDepthStencilState, OutputMerger)                \
	X(37, SOSetTargets, Rasterizer)                            \
	X(38, DrawAuto, Other)                                     \
	X(43, RSSetState, Rasterizer)                              \
	X(44, RSSetViewports, Rasterizer)                          \
	X(45, RSSetScissorRects, Rasterizer)                       \
	X(49, CopyStructureCount, Other)                           \
	X(55, SetResourceMinLOD, Other)                            \
	X(58, ExecuteCommandList, Other)                           \
	X(59, HSSetShaderResources, Resources)                     \
	X(60, HSSetShader, Shaders)                                \
	X(61, HSSetSamplers, Samplers)                             \
	X(62, HSSetConstantBuffers, Constants)                     \
	X(63, DSSetShaderResources, Resources)                     \
	X(64, DSSetShader, Shaders)                                \
	X(65, DSSetSamplers, Samplers)                             \
	X(66, DSSetConstantBuffers, Constants)                     \
	X(67, CSSetShaderResources, Resources)                     \
	X(68, CSSetUnorderedAccessViews, Resources)                \
	X(69, CSSetShader, Shaders)                                \
	X(70, CSSetSamplers, Samplers)                             \
	X(71, CSSetConstantBuffers, Constants)                     \
	X(110, ClearState, Other)                                  \
	X(114, FinishCommandList, Other)
