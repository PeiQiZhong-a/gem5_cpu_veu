"""Recreate the small trained INT8 texture classifier. Only training uses NumPy."""
import json
from pathlib import Path
import numpy as np

H, W, C = 2, 32, 32


def dataset(seed, count):
    rng = np.random.RandomState(seed)
    y, x = np.indices((H, W))
    labels = np.arange(count) % 3
    # Noisy stripes, horizontal bars and checkerboards. Random contrast and phase.
    phase = np.stack([x, y, x+y])[labels] + rng.randint(2, size=(count,1,1))
    signal = (1-2*(phase % 2))*rng.randint(3, 8, size=(count,1,1))
    return signal+rng.randint(-2, 3, size=signal.shape), labels


def windows(x):
    padded = np.pad(x, ((0,0), (1,1), (1,1), (0,0)))
    return np.stack([padded[:, i:i+H, j:j+W] for i in range(3) for j in range(3)], 3)


def quantize(x):
    return np.clip(np.floor(x), -128, 127)


def forward(x, params, labels=None):
    # Training uses a straight-through gradient for rounding and integer shifts.
    a, b, c, f = [np.rint(w).clip(-127,127) for w in params]
    v = windows(x[..., None])[...,0]
    z = quantize(v @ a / 4)
    t = windows(np.maximum(0, z))
    dw = quantize((t*b).sum(3) / 4)
    pw = quantize(dw @ c / 16)
    pool = np.floor(np.maximum(0,pw).mean((1,2)))
    scores = quantize(pool @ f / 8)
    if labels is None:
        return scores
    grad = np.exp(scores - scores.max(axis=1,keepdims=True))
    grad /= grad.sum(axis=1,keepdims=True)
    grad[np.arange(len(labels)),labels] -= 1
    grad /= len(labels)*8
    gf = pool.T @ grad
    gp = (grad @ f.T)[:,None,None,:]*(pw > 0)/(H*W*16)
    gc = dw.reshape(-1,C).T @ gp.reshape(-1,C)
    gd = gp @ c.T / 4
    gb = (gd[:,:,:,None,:]*t).sum((0,1,2))
    expanded = np.zeros((len(x), H+2, W+2, C))
    for k, kernel in enumerate(b):
        i, j = divmod(k,3)
        expanded[:,i:i+H,j:j+W] += gd*kernel
    gz = expanded[:,1:-1,1:-1] * (z > 0) / 4
    ga = v.reshape(-1,9).T @ gz.reshape(-1,C)
    return ga, gb, gc, gf


def train():
    rng = np.random.RandomState(20261222)
    x, y = dataset(99, 384)
    params = [rng.normal(size=shape)*2 for shape in [(9,C),(9,C),(C,C),(C,C)]]
    m, v = [0]*4, [0]*4
    for _ in range(80):
        idx = rng.choice(len(x),24,replace=False)
        for j, g in enumerate(forward(x[idx],params,y[idx])):
            m[j] = .9*m[j]+.1*g
            v[j] = .999*v[j]+.001*g*g
            params[j] -= .03*m[j]/(np.sqrt(v[j])+1e-8)
    held, labels = dataset(101, 192)
    out = forward(held,params)
    print('Held-out correct', (out.argmax(1) == labels).sum(), '/', len(labels))
    print('First three', out[:3].argmax(1))
    result = dict(samples=held[:3].reshape(-1).tolist(), labels=labels[:3].tolist(),
                  scores=out[:3].astype(int).tolist())
    for j, w in enumerate(params):
        # The depthwise driver consumes channel-major weights.
        result['w'+str(j+1)] = np.rint(w.T if j == 1 else w).clip(-127,127).astype(int).ravel().tolist()
    Path('trained.json').write_text(json.dumps(result,sort_keys=True)+'\n')


if __name__ == '__main__':
    train()
