/* SPDX-License-Identifier: LGPL-3.0-or-later */
/*
 * reims-vgpu の guest/bundle (LGPL-3.0-or-later を選ぶ) を、それより古い macOS の SDK (Xcode 26.3 の
 * MacOSX26.2.sdk) で作るための見出し。tools/mac/reims-guest-build.sh が、SDK に MTLTensorPlaneType が
 * 無い時だけ、bundle の ObjC++ のコンパイルに -include で読ませる。
 *
 * ここで宣言する名前は、bundle の中で次の形でしか使われない (reims 23111b3 で確かめた):
 *   - MTLComputePipelineDescriptor.forwardProgressUsage と MTLTextureViewDescriptor.minLOD:
 *     respondsToSelector: で確かめてから読む。ゲストの macOS 26.7.3 の Metal には forwardProgressUsage が
 *     無い (共有キャッシュに名前が無い) ので、その道は通らない
 *   - MTLForwardProgressUsage: 上の値を NSInteger として持ち、返すだけ
 *   - MTLTensorPlaneType と MTLTensorBufferAttachments (クラス。ポインタだけ): 「使えない」と答えるだけの
 *     メソッドの引数 (使わない)
 * 型は Metal の流儀に合わせた見立て (LOD は float、列挙は NSInteger の幅)。値の並びは宣言しない。
 * 新しい SDK で作る時は読ませない (同じ名前がぶつかる)。
 */
#ifndef YDK_REIMS_SDK_COMPAT_H
#define YDK_REIMS_SDK_COMPAT_H
#ifdef __OBJC__
#import <Metal/Metal.h>

typedef NSInteger MTLForwardProgressUsage;
typedef NSInteger MTLTensorPlaneType;
@class MTLTensorBufferAttachments;

@interface MTLComputePipelineDescriptor (YdkReimsSdkCompat)
@property (nonatomic) MTLForwardProgressUsage forwardProgressUsage;
@end

@interface MTLTextureViewDescriptor (YdkReimsSdkCompat)
@property (nonatomic) float minLOD;
@end

#endif /* __OBJC__ */
#endif /* YDK_REIMS_SDK_COMPAT_H */
