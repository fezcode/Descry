---
title: Math rendering
tags: [demo, math]
---

# LaTeX math

Descry typesets inline `$…$` and display `$$…$$` LaTeX math the way
Obsidian does: fractions, roots, big operators with limits, matrices,
aligned equations and the usual symbols, in Latin Modern Math.

## Inline

Euler's identity $e^{i\pi} + 1 = 0$ is famous. A bound like
$\alpha \leq \beta \times \gamma$ and a set test $x \in \mathbb{R}$ read
cleanly inline.

The quadratic roots are $x = \frac{-b \pm \sqrt{b^2 - 4ac}}{2a}$.

## Display

$$ \sum_{i=1}^{n} i = \frac{n(n+1)}{2} $$

$$ \int_{0}^{\infty} e^{-x^2} \, dx = \frac{\sqrt{\pi}}{2} $$

## Mixed prose

When $n \rightarrow \infty$ the error $\epsilon \to 0$, so
$f(x) \approx g(x)$ for all $x \geq x_0$. Note that a literal price like
$5 or $10 (no closing pair around a non-math run) stays literal.

## Environments

$$
\begin{aligned}
f(x) &= ax^2 + bx + c \\
f'(x) &= 2ax + b
\end{aligned}
$$

$$
A = \begin{pmatrix} 1 & 2 \\ 3 & 4 \end{pmatrix}, \quad
|x| = \begin{cases} x & x \ge 0 \\ -x & \text{otherwise} \end{cases}
$$
