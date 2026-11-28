#!/bin/env python

from PIL import Image, ImageDraw
from math import *
from os import urandom
from sys import argv

tsl = 64
image_width = tsl * 18 + trunc(tsl / 2)
image_height = tsl * 13 + trunc(tsl / 4)

n_columns = ceil(image_width / tsl)
n_rows = ceil(image_height / tsl)
n_tiles = n_columns * n_rows

print("Generating image (width,height) = ({},{}), (columns,rows) = ({},{})".format(
    image_width, image_height, n_columns, n_rows))

im = Image.new('RGB', (image_width, image_height), (0, 0, 0))
draw = ImageDraw.Draw(im)

def gen_horizontal_band_tile(col, row, n_bands, width, height):
    x = col * tsl
    y = row * tsl
    band_height = trunc(height / n_bands)
    hue_step = round(360 / n_bands)
    x0 = x
    x1 = x0 + width
    for band in range(0, n_bands - 1):
        y0 = y + band * band_height
        y1 = y0 + band_height
        hue = band * hue_step
        draw.rectangle([x0, y0, x1, y1], 'hsv({}, 100%, 100%)'.format(hue))
    y0 = y + (n_bands - 1) * band_height
    y1 = y + height
    hue = (n_bands - 1) * hue_step
    draw.rectangle([x0, y0, x1, y1], 'hsv({}, 100%, 100%)'.format(hue))

def gen_vertical_band_tile(col, row, n_bands, width, height):
    x = col * tsl
    y = row * tsl
    band_width = trunc(width / n_bands)
    hue_step = round(360 / n_bands)
    y0 = y
    y1 = y0 + height
    for band in range(0, n_bands - 1):
        x0 = x + band * band_width
        x1 = x0 + band_width
        hue = band * hue_step
        draw.rectangle([x0, y0, x1, y1], 'hsv({}, 100%, 100%)'.format(hue))
    x0 = x + (n_bands - 1) * band_width
    x1 = x + height
    hue = (n_bands - 1) * hue_step
    draw.rectangle([x0, y0, x1, y1], 'hsv({}, 100%, 100%)'.format(hue))

def gen_run_tile(col, row, run_length, width, height):
    for y in range(0, height):
        for x in range(0, width, run_length):
            run = y * trunc(width / run_length) + trunc(x / run_length)
            colour = ((run & 7) << 5, ((run >> 3) & 7) << 5, (run >> 6) << 5)
            x0 = col * tsl + x
            y0 = row * tsl + y
            draw.rectangle([x0, y0, x0 + run_length - 1, y0], colour)

def gen_noisy_tile(col, row, width, height):
    noise = urandom(3 * width * height)
    tile = Image.frombytes('RGB', (width, height), noise, 'raw', 'RGB')
    im.paste(tile, (col * tsl, row * tsl))

for tile in range(0, n_tiles):
    col = tile % n_columns
    row = trunc(tile / n_columns)
    bands = 1 + (trunc(tile / 4) % tsl)
    if tile % 4 == 0:
        gen_horizontal_band_tile(col, row, bands, tsl, tsl)
    if tile % 4 == 1:
        gen_vertical_band_tile(col, row, bands, tsl, tsl)
    if tile % 4 == 2:
        gen_noisy_tile(col, row, tsl, tsl)
    if tile % 4 == 3:
        gen_run_tile(col, row, 8, tsl, tsl)

im.save(argv[1])
