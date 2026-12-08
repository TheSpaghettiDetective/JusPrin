<!-- ai-description: Read before telling the person how to change a model's shape by hand: make a hole, add a box or other shape, join or subtract parts, put one part on top of or against another, cut in two with pegs, or simplify to fewer triangles. -->

# Changing a model's shape

How to make a hole in a model, add a plain shape to it, join two parts or take one out of the other, put one part on top of another, cut it in two with pegs, and give it fewer triangles.

Names in bold are the words on screen. Most of these start from the menu that opens when you right-click an object in the 3D view. **More**, the last button in the row above a selected object, opens the same menu.

<!-- ai: These are the by-hand steps. When the person asks me to, I can add a box or a cylinder to an object myself, as a solid part or as a hole, make several objects into one, and cut an object flat with no pegs; I give these steps when they want to do it themselves or ask how. I cannot add the other shapes, join or subtract parts with Mesh Boolean, add pegs to a cut, or simplify a model, so for those I give these steps with their own sizes filled in. When they say where a hole should go, I read the object's size first and work out the numbers they type under Position, measured from the object's middle. I cannot lift an object or a part off the plate: whatever I move stays at the same height. When they want one piece on top of another, inside it, sticking out of it or against it, I do not tell them it cannot be done. I make the pieces one object myself if they agree, then give the steps under "Put one part on top of another" with the height they add worked out from the sizes I read. I never tell them to type a height for an object on its own: the app drops it straight back onto the plate. -->

## Make a hole or a slot

A hole is a shape that the app takes away from the object when it slices it. The app calls it a negative part.

![The Plates tab listing the object's part and the negative part under it](pictures/changing-a-model/hole-parts.png)

1. Select the object, then right-click it in the 3D view, or click **More**.
2. Choose **Add Negative Part**, then the shape of the hole: **Cylinder** for a round hole, or **Cube** for a square hole or a slot.
3. A window asks for the shape's size. For a cylinder, type the hole's width under **Diameter** and its depth under **Height**, then click **OK**. A height greater than the object makes the hole go all the way through it.
4. The shape is added beside the object's front right corner, and it is selected. Press M, or click Move, the first button in the row. Under **Position**, with **Object coordinates** chosen, the numbers are where the middle of the shape is, measured from the middle of the object. Type 0 in each of the three boxes and press Return after each, and the hole goes through the middle of the object. To put it elsewhere, type how many millimetres from the middle it should be along each axis.
5. Click Move again, or **Done**, to close it.

![The hole's shape moved to the middle of the object, with the Move tool open](pictures/changing-a-model/hole-move.png)

The 3D view shows the hole's shape over the object; the object itself looks whole until it is sliced. The Plates tab lists the shape under the object as a negative part. Click it there to select it again, to move it or to delete it.

## Add a box, cylinder or other shape

To add a shape to an object, so that it prints as part of it:

1. Select the object, then right-click it, or click **More**.
2. Choose **Add Part**, then **Cube**, **Cylinder**, **Sphere**, **Cone**, **Disc** or **Torus**.
3. Type the shape's size in the window that opens, such as **X**, **Y** and **Z** for a cube, then click **OK**. Tick **Uniform scale** first to have the other sizes change in proportion when you change one.
4. The shape is added beside the object's front right corner. Move it with Move, as for a hole.

To add a shape as an object of its own, right-click an empty part of the plate, away from any object. Choose **Add Primitive**, then the shape, and type its size. The shape is added in the middle of the plate. If it lands on another object, move it, or choose **Arrange** in the plate's menu in the Plates tab.

## Join two parts, or take one out of the other

The Mesh Boolean tool joins two parts of one object into one part, or takes one away from the other. It works only on the parts of one object.

1. If the two shapes are separate objects, make them one object first. Select one, hold Cmd on a Mac or Ctrl on Windows and Linux, and click the other. Right-click one of them and choose **Assemble**. A piece left by a cut cannot be assembled this way, and **Assemble** is not in the menu then.
2. Select the object and press B. Choosing **Modify**, then **Mesh boolean**, in its menu does the same. The tool opens under the row of buttons.
3. Choose what to do: **Union** joins the two parts, **Difference** takes the second part away from the first, and **Intersection** keeps only where they overlap.
4. Click the first part in the 3D view, then the second. Beside each, the tool shows **1 selected** and the part's name. For **Difference** the two rows are called **Subtract from** and **Subtract with**.
5. For **Difference** and **Intersection**, tick **Delete input** to remove the second part once it is used. Otherwise it stays.
6. Press the button with the same name, **Union**, **Difference** or **Intersection**. The result replaces the first part, named after it with "difference", "union" or "intersection" added. **Intersection** needs the two parts to overlap. When they do not, nothing changes and the print issues show **Unable to perform boolean operation on selected parts**.

![The Mesh Boolean tool with Difference chosen and a part picked for each side](pictures/changing-a-model/boolean.png)

## Put one part on top of another

Typing a height under Move does not lift an object that stands on its own: the app drops every object back onto the plate. A part of an object can sit at any height, so make the two pieces one object first.

1. Select one piece, hold Cmd on a Mac or Ctrl on Windows and Linux, and click the other. Right-click one of them and choose **Assemble**. They become one object, and the Plates tab lists each piece under it as a part.
2. In the Plates tab, click the part to lift. If the parts are not listed, click the arrow beside the object first.
3. Press M, or click Move. Under **Position**, with **Object coordinates** chosen, add the height to lift it by to the number under Z, and press Return. To stand it on a part 18 mm tall, add 18. To have it sink in, such as a logo that should stand out 2 mm from a face, lift it by less.
4. Move it sideways the same way, with the numbers under X and Y, then click Move again to close it.

![A part lifted onto the top of another part of the same object, with the Move tool open](pictures/changing-a-model/stacked.png)

To put a flat face of one part against a flat face of another, centred on it, use the Assembly tool instead of typing numbers:

1. Make the two pieces one object with **Assemble**, as above, and select it.
2. Press Y. The tool opens under the row of buttons.
3. Click the face of the part that stays where it is. **Face 1 (Fixed)** then shows **Plane**.
4. Click the face of the part to move that should touch it. **Face 2 (Moving)** then shows **Plane**. To reach a face that points down or away, drag in an empty part of the 3D view to turn it.
5. Click **Center coincidence**. The moving part turns and moves so the two faces touch, centred on each other.
6. Click **Done**.

To see how a separate object would sit on another without joining them, right-click it and untick **Auto Drop**. It then stays at the height typed under Move. It does not print that way: slicing stops and says the object has an empty first layer and can't be printed. Tick **Auto Drop** again to put it back onto the plate.

## Cut an object in two with pegs

1. Select the object and press C. The cut tool shows a plane through the middle of the object. Drag the plane to move it, or type its height under **Cut position**.
2. Click **Add connectors**. The view turns to face the cut.
3. Click the cut face where each peg should go. **Type** chooses the kind of peg, **Plug**, **Dowel** or **Snap**, and **Depth** and **Size** set how long and how thick it is.
4. Click **Confirm connectors**, then **Perform cut**.

![The cut face with one peg placed on it](pictures/changing-a-model/connectors.png)

The object becomes two objects. With **Plug**, the peg is part of one piece and the other piece has a hole that fits it. The Plates tab lists the peg under one piece as a part, and the hole under the other as a negative part.

## Give a model fewer triangles

A model made of a great many triangles is slow to move and to slice. Simplify keeps its shape with fewer of them.

1. Select the object and right-click it. Choose **Modify**, then **Simplify Model**. If the object is made of several parts, click the part you want in the Plates tab first, then right-click it in the 3D view.
2. In the tool that opens, choose how much detail to keep under **Detail level**, or choose **Decimate ratio** and set how much to remove. The tool shows how many triangles will be left. Tick **Show wireframe** to see them.
3. Click **Apply**, or **Cancel** to leave the model as it is. Undo puts the model back the way it was.
