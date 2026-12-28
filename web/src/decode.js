// SPDX-License-Identifier: AGPL-3.0-or-later
// Additional permission under AGPL section 7: see ADDITIONAL-PERMISSION.md
// a music file: what it is called, and its sound from any place on. Read as it plays, so length does not matter
import { ADTS, AudioSampleSink, BlobSource, FLAC, Input, MATROSKA, MP3, MP4, OGG, QTFF, WAVE, WEBM } from 'mediabunny'

const FORMATS = [MP3, MP4, FLAC, OGG, WAVE, ADTS, QTFF, WEBM, MATROSKA]

export class Unplayable extends Error {}

// all channels into two
export function stereo(ch) {
  if (ch.length === 1) return [ch[0], ch[0]]
  if (ch.length === 2) return ch
  // left, right, centre, bass, left behind, right behind: the order files have them in
  const c = Math.SQRT1_2
  const quad = ch.length === 4
  const [L, R] = ch
  const C = quad ? null : ch[2]
  const [Ls, Rs] = quad ? [ch[2], ch[3]] : [ch[4], ch[5]]
  const scale = 1 / (1 + (C ? c : 0) + (Ls ? c : 0))
  return [[L, Ls], [R, Rs]].map(([a, b]) => a.map((v, i) => scale * (v + (C ? c * C[i] : 0) + (b ? c * b[i] : 0))))
}

export async function openFile(file) {
  const input = new Input({ formats: FORMATS, source: new BlobSource(file) })
  let track
  try {
    track = await input.getPrimaryAudioTrack()
  } catch {
    throw new Unplayable('not a music file this browser can read')
  }
  if (!track) throw new Unplayable('there is no sound in this file')
  if (!(await track.canDecode())) throw new Unplayable(`this browser cannot play ${(await track.getCodec()) ?? 'this kind of file'}`)
  const [duration, rate, tags] = await Promise.all([
    track.computeDuration(), track.getSampleRate(), input.getMetadataTags().catch(() => ({})),
  ])
  const picture = tags.images?.find(i => i.kind === 'coverFront') ?? tags.images?.[0]
  return {
    duration,
    rate,
    title: tags.title?.trim() || file.name.replace(/\.[^.]+$/, ''),
    artist: tags.artist?.trim() || tags.albumArtist?.trim() || '',
    album: tags.album?.trim() || '',
    picture: picture ? new Blob([picture.data], { type: picture.mimeType }) : null,
    // [left, right] pieces from `start` seconds on
    async *sound(start = 0) {
      for await (const s of new AudioSampleSink(track).samples(start)) {
        const n = s.numberOfFrames
        const ch = Array.from({ length: s.numberOfChannels }, (_, i) => {
          const x = new Float32Array(n)
          s.copyTo(x, { planeIndex: i, format: 'f32-planar' })
          return x
        })
        const skip = Math.max(0, Math.min(n, Math.round((start - s.timestamp) * s.sampleRate)))
        s.close()
        if (skip < n) yield stereo(ch).map(x => x.subarray(skip))
      }
    },
  }
}
