import React from 'react';
import { Composition } from 'remotion';
import { PageForgeVideo, totalFrames, FPS } from './Video';

// PageForge: version 1 (voice Daniel). PageForgeV2: academic tone (voice Eric). PageForgeV3: V2 plus operations scene (Eric).
export const Root: React.FC = () => (
  <>
    <Composition id="PageForge" component={PageForgeVideo} defaultProps={{ v: 'v1' as const }} durationInFrames={totalFrames('v1')} fps={FPS} width={1920} height={1080} />
    <Composition id="PageForgeV3" component={PageForgeVideo} defaultProps={{ v: 'v3' as const }} durationInFrames={totalFrames('v3')} fps={FPS} width={1920} height={1080} />
    <Composition id="PageForgeV2" component={PageForgeVideo} defaultProps={{ v: 'v2' as const }} durationInFrames={totalFrames('v2')} fps={FPS} width={1920} height={1080} />
  </>
);
