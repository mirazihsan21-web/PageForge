import React from 'react';
import { Composition } from 'remotion';
import { PageForgeVideo, totalFrames, FPS } from './Video';

// PageForge: version 1 (voice Daniel). PageForgeV2: academic tone (voice Eric).
export const Root: React.FC = () => (
  <>
    <Composition id="PageForge" component={PageForgeVideo} defaultProps={{ v: 'v1' as const }} durationInFrames={totalFrames('v1')} fps={FPS} width={1920} height={1080} />
    <Composition id="PageForgeV2" component={PageForgeVideo} defaultProps={{ v: 'v2' as const }} durationInFrames={totalFrames('v2')} fps={FPS} width={1920} height={1080} />
  </>
);
